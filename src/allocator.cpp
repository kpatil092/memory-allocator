#include "memory_allocator/allocator.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <thread>
#include <stdexcept>
#include <vector>
#include <unistd.h>
#include <sys/mman.h>

namespace memory_allocator {
namespace {

constexpr std::uint64_t kAllocatedMagic = 0x4D454D414C4C4F43ULL; // "MEMALLOC"
constexpr std::uint64_t kFreeMagic      = 0x46524545464F5247ULL; // "FREEFORG"
constexpr std::uint64_t kCachedMagic    = 0x4341434845444D46ULL; // "CACHEDMF"
constexpr std::size_t kThreadCacheCapacity = 16;
constexpr std::size_t kLargeCacheLimit = 16 * 1024 * 1024;
constexpr std::size_t kAlignment = alignof(std::max_align_t);
constexpr std::array<std::size_t, 16> kSizeClasses = {
    16, 32, 48, 64, 96, 128, 192, 256,
    384, 512, 768, 1024, 1536, 2048, 3072, 4096
};
constexpr std::size_t kNumClasses = kSizeClasses.size();

auto align_up(std::size_t value, std::size_t alignment) -> std::size_t {
    return (value + alignment - 1) & ~(alignment - 1);
}

std::size_t round_up_to_multiple(std::size_t value, std::size_t multiple) {
    if (value > std::numeric_limits<std::size_t>::max() - (multiple - 1)) {
        throw std::bad_alloc();
    }
    return ((value + multiple - 1) / multiple) * multiple;
}

std::atomic<std::uint64_t> g_next_thread_token{0};

} // namespace

struct Allocator::Impl {
    struct Arena;
    struct Slab;

    struct alignas(std::max_align_t) BlockHeader {
        std::uint64_t magic = 0;
        std::uint32_t kind = 0; // 0 = slab slot, 1 = standalone mapping
        std::uint32_t class_index = 0;
        std::size_t requested = 0;
        std::size_t capacity = 0;
        Slab* slab = nullptr;
        Arena* arena = nullptr;
        Allocator* allocator = nullptr;
        BlockHeader* next_free = nullptr;
        std::size_t mapping_size = 0;
        BlockHeader* large_prev = nullptr;
        BlockHeader* large_next = nullptr;
    };

    struct Slab {
        std::size_t mapping_size = 0;
        std::size_t block_size = 0;
        std::size_t block_count = 0;
        std::size_t live_count = 0;
        std::size_t class_index = 0;
        BlockHeader* free_head = nullptr;
        Slab* next_available = nullptr;
        Slab* next_all = nullptr;
    };

    struct ClassState {
        Slab* available = nullptr;
        Slab* empty = nullptr;
    };

    struct Arena {
        std::mutex mutex;
        std::array<ClassState, kNumClasses> classes{};
        Slab* all_slabs = nullptr;
    };

    // Each thread owns one bounded magazine per allocator. Blocks in a magazine
    // remain reserved in their slab until flushed back to the owning arena.
    struct ThreadCache {
        Impl* owner = nullptr;
        ThreadCache* next = nullptr;
        std::array<std::array<BlockHeader*, kThreadCacheCapacity>, kNumClasses> slots{};
        std::array<std::size_t, kNumClasses> counts{};
        ~ThreadCache();
    };

    explicit Impl(Allocator* owner, AllocatorConfig config)
        : allocator(owner), caches_enabled(config.enable_caches) {
        const long page = ::sysconf(_SC_PAGESIZE);
        if (page <= 0) {
            throw std::runtime_error("unable to determine OS page size");
        }
        page_size = static_cast<std::size_t>(page);
        if (config.slab_bytes < page_size) {
            throw std::invalid_argument("slab_bytes must be at least one OS page");
        }
        slab_bytes = round_up_to_multiple(config.slab_bytes, page_size);

        std::size_t count = config.arena_count;
        if (count == 0) {
            const unsigned int hc = std::thread::hardware_concurrency();
            count = std::clamp<std::size_t>(hc == 0 ? 4 : hc, 1, 16);
        }
        count = std::max<std::size_t>(1, count);
        arenas.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            arenas.push_back(std::make_unique<Arena>());
        }
    }

    ~Impl() {
        // The API contract requires that no operation races with destruction.
        // Flush every registered magazine before unmapping its backing slabs.
        {
            std::lock_guard<std::mutex> registry_guard(cache_registry_mutex);
            ThreadCache* cache = cache_head;
            while (cache != nullptr) {
                ThreadCache* next = cache->next;
                flush_cache(*cache);
                cache->owner = nullptr;
                cache->next = nullptr;
                cache = next;
            }
            cache_head = nullptr;
        }
        for (auto& arena_ptr : arenas) {
            Slab* slab = arena_ptr->all_slabs;
            while (slab != nullptr) {
                Slab* next = slab->next_all;
                ::munmap(slab, slab->mapping_size);
                slab = next;
            }
        }
        BlockHeader* large = large_head;
        while (large != nullptr) {
            BlockHeader* next = large->large_next;
            ::munmap(large, large->mapping_size);
            large = next;
        }
        large = large_free_head;
        while (large != nullptr) {
            BlockHeader* next = large->large_next;
            ::munmap(large, large->mapping_size);
            large = next;
        }
    }

    Arena& current_arena() noexcept {
        thread_local const std::uint64_t token =
            g_next_thread_token.fetch_add(1, std::memory_order_relaxed);
        return *arenas[static_cast<std::size_t>(token % arenas.size())];
    }

    ThreadCache& current_cache() {
        // A thread can use multiple allocator instances. Keep one bounded cache
        // per instance and register it so allocator destruction can flush it.
        thread_local std::vector<std::unique_ptr<ThreadCache>> caches;
        for (const auto& cache : caches) {
            if (cache->owner == this) {
                return *cache;
            }
        }

        auto cache = std::make_unique<ThreadCache>();
        cache->owner = this;
        ThreadCache* raw = cache.get();
        {
            std::lock_guard<std::mutex> guard(cache_registry_mutex);
            raw->next = cache_head;
            cache_head = raw;
        }
        caches.push_back(std::move(cache));
        return *raw;
    }

    void unregister_cache(ThreadCache* target) noexcept {
        // Called by the thread-local cache destructor after its thread has
        // stopped using the allocator. Concurrent allocator destruction is
        // explicitly outside the public API contract.
        std::lock_guard<std::mutex> guard(cache_registry_mutex);
        if (target->owner == nullptr) {
            return;
        }
        flush_cache(*target);
        ThreadCache** cursor = &cache_head;
        while (*cursor != nullptr) {
            if (*cursor == target) {
                *cursor = target->next;
                break;
            }
            cursor = &((*cursor)->next);
        }
        target->owner = nullptr;
        target->next = nullptr;
    }

    void reclaim_empty_slabs(Arena& arena, std::size_t class_index) noexcept {
        auto& state = arena.classes[class_index];
        Slab* retained_empty = nullptr;
        Slab** cursor = &arena.all_slabs;
        while (*cursor != nullptr) {
            Slab* slab = *cursor;
            if (slab->class_index != class_index || slab->live_count != 0) {
                cursor = &slab->next_all;
                continue;
            }
            if (retained_empty == nullptr) {
                retained_empty = slab;
                cursor = &slab->next_all;
                continue;
            }

            remove_available(state, slab);
            *cursor = slab->next_all;
            const std::size_t mapped = slab->mapping_size;
            remove_mapped(mapped);
            ::munmap(slab, mapped);
        }
        state.empty = retained_empty;
    }

    void return_cached_block(BlockHeader* header) noexcept {
        Arena* arena = header->arena;
        Slab* slab = header->slab;
        const std::size_t class_index = header->class_index;
        std::lock_guard<std::mutex> guard(arena->mutex);
        if (header->magic != kCachedMagic) {
            return;
        }
        auto& state = arena->classes[class_index];
        if (slab->free_head == nullptr) {
            slab->next_available = state.available;
            state.available = slab;
        }
        header->magic = kFreeMagic;
        header->requested = 0;
        header->next_free = slab->free_head;
        slab->free_head = header;
        if (slab->live_count > 0) {
            --slab->live_count;
        }
    }

    void flush_cache_class(ThreadCache& cache, std::size_t class_index,
                           std::size_t number_to_flush) noexcept {
        auto& count = cache.counts[class_index];
        const std::size_t actual = std::min(count, number_to_flush);
        std::array<Arena*, kThreadCacheCapacity> affected{};
        std::size_t affected_count = 0;

        for (std::size_t i = 0; i < actual; ++i) {
            BlockHeader* header = cache.slots[class_index][--count];
            cache.slots[class_index][count] = nullptr;
            Arena* arena = header->arena;
            bool seen = false;
            for (std::size_t j = 0; j < affected_count; ++j) {
                if (affected[j] == arena) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                affected[affected_count++] = arena;
            }
            return_cached_block(header);
        }

        // Reclamation is delayed until the entire batch has been returned so
        // that a slab cannot be unmapped while another cached block references it.
        for (std::size_t i = 0; i < affected_count; ++i) {
            std::lock_guard<std::mutex> guard(affected[i]->mutex);
            reclaim_empty_slabs(*affected[i], class_index);
        }
    }

    void flush_cache(ThreadCache& cache) noexcept {
        for (std::size_t class_index = 0; class_index < kNumClasses; ++class_index) {
            flush_cache_class(cache, class_index, cache.counts[class_index]);
        }
    }

    std::size_t find_size_class(std::size_t size) const noexcept {
        const auto it = std::lower_bound(kSizeClasses.begin(), kSizeClasses.end(), size);
        return static_cast<std::size_t>(it - kSizeClasses.begin());
    }

    void update_peak(std::atomic<std::uint64_t>& peak, std::uint64_t value) noexcept {
        std::uint64_t previous = peak.load(std::memory_order_relaxed);
        while (previous < value &&
               !peak.compare_exchange_weak(previous, value,
                                           std::memory_order_relaxed,
                                           std::memory_order_relaxed)) {
        }
    }

    void add_mapped(std::size_t bytes) noexcept {
        const auto now = mapped_bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
        update_peak(peak_mapped_bytes, now);
    }

    void remove_mapped(std::size_t bytes) noexcept {
        mapped_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    }

    void add_live(std::size_t bytes) noexcept {
        live_allocations.fetch_add(1, std::memory_order_relaxed);
        const auto now = live_bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
        update_peak(peak_live_bytes, now);
        total_allocations.fetch_add(1, std::memory_order_relaxed);
    }

    void remove_live(std::size_t bytes) noexcept {
        live_allocations.fetch_sub(1, std::memory_order_relaxed);
        live_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        total_deallocations.fetch_add(1, std::memory_order_relaxed);
    }

    void adjust_live_bytes(std::size_t old_size, std::size_t new_size) noexcept {
        if (new_size >= old_size) {
            const auto delta = new_size - old_size;
            const auto now = live_bytes.fetch_add(delta, std::memory_order_relaxed) + delta;
            update_peak(peak_live_bytes, now);
        } else {
            live_bytes.fetch_sub(old_size - new_size, std::memory_order_relaxed);
        }
    }

    Slab* create_slab(Arena& arena, std::size_t class_index) {
        void* mapping = ::mmap(nullptr, slab_bytes, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED) {
            throw std::bad_alloc();
        }
        auto* slab = new (mapping) Slab{};
        slab->mapping_size = slab_bytes;
        slab->class_index = class_index;
        slab->block_size = align_up(sizeof(BlockHeader) + kSizeClasses[class_index], kAlignment);

        const auto base = reinterpret_cast<std::uintptr_t>(mapping);
        const auto start = align_up(base + sizeof(Slab), kAlignment);
        const auto end = base + slab_bytes;
        slab->block_count = (end - start) / slab->block_size;
        if (slab->block_count == 0) {
            ::munmap(mapping, slab_bytes);
            throw std::bad_alloc();
        }

        for (std::size_t i = 0; i < slab->block_count; ++i) {
            auto* address = reinterpret_cast<void*>(start + i * slab->block_size);
            auto* header = new (address) BlockHeader{};
            header->magic = kFreeMagic;
            header->kind = 0;
            header->class_index = static_cast<std::uint32_t>(class_index);
            header->capacity = kSizeClasses[class_index];
            header->slab = slab;
            header->arena = &arena;
            header->allocator = allocator;
            header->next_free = slab->free_head;
            slab->free_head = header;
        }

        slab->next_all = arena.all_slabs;
        arena.all_slabs = slab;
        auto& state = arena.classes[class_index];
        slab->next_available = state.available;
        state.available = slab;
        add_mapped(slab_bytes);
        return slab;
    }

    void remove_available(ClassState& state, Slab* target) noexcept {
        Slab** cursor = &state.available;
        while (*cursor != nullptr) {
            if (*cursor == target) {
                *cursor = target->next_available;
                target->next_available = nullptr;
                return;
            }
            cursor = &((*cursor)->next_available);
        }
    }

    void remove_all_slabs(Arena& arena, Slab* target) noexcept {
        Slab** cursor = &arena.all_slabs;
        while (*cursor != nullptr) {
            if (*cursor == target) {
                *cursor = target->next_all;
                target->next_all = nullptr;
                return;
            }
            cursor = &((*cursor)->next_all);
        }
    }

    void* allocate_small(std::size_t size, std::size_t class_index) {
        ThreadCache* cache = nullptr;
        try {
            if (caches_enabled) {
                cache = &current_cache();
            }
        } catch (const std::bad_alloc&) {
            // Cache metadata is an optimization. Fall back to the arena path.
        }

        if (cache != nullptr && cache->counts[class_index] != 0) {
            BlockHeader* header = cache->slots[class_index][--cache->counts[class_index]];
            cache->slots[class_index][cache->counts[class_index]] = nullptr;
            header->magic = kAllocatedMagic;
            header->requested = size;
            header->capacity = kSizeClasses[class_index];
            header->allocator = allocator;
            add_live(size);
            return static_cast<void*>(header + 1);
        }

        Arena& arena = current_arena();
        std::lock_guard<std::mutex> guard(arena.mutex);
        auto& state = arena.classes[class_index];
        if (state.available == nullptr) {
            create_slab(arena, class_index);
        }

        Slab* slab = state.available;
        BlockHeader* header = slab->free_head;
        slab->free_head = header->next_free;
        header->next_free = nullptr;
        if (slab->free_head == nullptr) {
            state.available = slab->next_available;
            slab->next_available = nullptr;
        }
        if (state.empty == slab) {
            state.empty = nullptr;
        }
        ++slab->live_count;

        header->magic = kAllocatedMagic;
        header->requested = size;
        header->capacity = kSizeClasses[class_index];
        header->allocator = allocator;
        add_live(size);
        return static_cast<void*>(header + 1);
    }

    void* allocate_large(std::size_t size) {
        if (size > std::numeric_limits<std::size_t>::max() - sizeof(BlockHeader)) {
            throw std::bad_alloc();
        }
        const std::size_t required_mapping =
            round_up_to_multiple(sizeof(BlockHeader) + size, page_size);
        BlockHeader* header = nullptr;
        std::size_t mapping_size = required_mapping;

        {
            std::lock_guard<std::mutex> guard(large_mutex);
            if (caches_enabled) {
                // Best-fit reuse among bounded retained mappings avoids repeated
                // mmap/munmap calls for recurring large allocation sizes.
                BlockHeader* best = nullptr;
                for (BlockHeader* candidate = large_free_head; candidate != nullptr;
                     candidate = candidate->large_next) {
                    if (candidate->mapping_size >= required_mapping &&
                        (best == nullptr || candidate->mapping_size < best->mapping_size)) {
                        best = candidate;
                    }
                }
                if (best != nullptr) {
                    header = best;
                    mapping_size = best->mapping_size;
                    if (best->large_prev != nullptr) {
                        best->large_prev->large_next = best->large_next;
                    } else {
                        large_free_head = best->large_next;
                    }
                    if (best->large_next != nullptr) {
                        best->large_next->large_prev = best->large_prev;
                    }
                    best->large_prev = nullptr;
                    best->large_next = nullptr;
                    large_cached_bytes -= mapping_size;
                }
            }
        }

        if (header == nullptr) {
            void* mapping = ::mmap(nullptr, required_mapping, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (mapping == MAP_FAILED) {
                throw std::bad_alloc();
            }
            header = new (mapping) BlockHeader{};
            mapping_size = required_mapping;
            add_mapped(mapping_size);
        }

        header->magic = kAllocatedMagic;
        header->kind = 1;
        header->class_index = 0;
        header->requested = size;
        header->capacity = mapping_size - sizeof(BlockHeader);
        header->slab = nullptr;
        header->arena = nullptr;
        header->allocator = allocator;
        header->mapping_size = mapping_size;
        header->large_prev = nullptr;
        header->large_next = nullptr;
        {
            std::lock_guard<std::mutex> guard(large_mutex);
            header->large_next = large_head;
            if (large_head != nullptr) {
                large_head->large_prev = header;
            }
            large_head = header;
        }
        add_live(size);
        return static_cast<void*>(header + 1);
    }

    void* allocate(std::size_t size) {
        if (size == 0) {
            size = 1;
        }
        if (size <= kSizeClasses.back()) {
            return allocate_small(size, find_size_class(size));
        }
        return allocate_large(size);
    }

    void deallocate(void* ptr) noexcept {
        if (ptr == nullptr) {
            return;
        }
        auto* header = static_cast<BlockHeader*>(ptr) - 1;
        // Passing foreign, stale, or already-freed pointers violates the API contract.
        if (header->magic != kAllocatedMagic || header->allocator != allocator) {
            return;
        }

        if (header->kind == 1) {
            const std::size_t requested = header->requested;
            const std::size_t mapped = header->mapping_size;
            bool retained = false;
            {
                std::lock_guard<std::mutex> guard(large_mutex);
                if (header->large_prev != nullptr) {
                    header->large_prev->large_next = header->large_next;
                } else {
                    large_head = header->large_next;
                }
                if (header->large_next != nullptr) {
                    header->large_next->large_prev = header->large_prev;
                }
                header->large_prev = nullptr;
                header->large_next = nullptr;
                header->magic = kFreeMagic;
                header->requested = 0;
                if (caches_enabled && mapped <= kLargeCacheLimit -
                    std::min(large_cached_bytes, kLargeCacheLimit)) {
                    header->large_next = large_free_head;
                    if (large_free_head != nullptr) {
                        large_free_head->large_prev = header;
                    }
                    large_free_head = header;
                    large_cached_bytes += mapped;
                    retained = true;
                }
            }
            remove_live(requested);
            if (!retained) {
                remove_mapped(mapped);
                ::munmap(header, mapped);
            }
            return;
        }

        const std::size_t requested = header->requested;
        const std::size_t class_index = header->class_index;
        ThreadCache* cache = nullptr;
        try {
            if (caches_enabled) {
                cache = &current_cache();
            }
        } catch (...) {
            // deallocate is noexcept; if cache metadata cannot be obtained,
            // return the block directly to its owning arena.
        }

        if (cache != nullptr) {
            if (cache->counts[class_index] == kThreadCacheCapacity) {
                flush_cache_class(*cache, class_index, kThreadCacheCapacity / 2);
            }
            header->magic = kCachedMagic;
            header->requested = 0;
            cache->slots[class_index][cache->counts[class_index]++] = header;
            remove_live(requested);
            return;
        }

        Slab* slab = header->slab;
        Arena* arena = header->arena;
        std::lock_guard<std::mutex> guard(arena->mutex);
        if (header->magic != kAllocatedMagic) {
            return;
        }
        auto& state = arena->classes[class_index];
        if (slab->free_head == nullptr) {
            slab->next_available = state.available;
            state.available = slab;
        }
        header->magic = kFreeMagic;
        header->requested = 0;
        header->next_free = slab->free_head;
        slab->free_head = header;
        if (slab->live_count > 0) {
            --slab->live_count;
        }
        remove_live(requested);
        reclaim_empty_slabs(*arena, class_index);
    }

    void update_in_place(BlockHeader* header, std::size_t new_size) noexcept {
        adjust_live_bytes(header->requested, new_size);
        header->requested = new_size;
    }

    Allocator* allocator;
    bool caches_enabled = true;
    std::size_t page_size = 4096;
    std::size_t slab_bytes = 64 * 1024;
    std::vector<std::unique_ptr<Arena>> arenas;
    std::mutex cache_registry_mutex;
    ThreadCache* cache_head = nullptr;
    mutable std::mutex large_mutex;
    BlockHeader* large_head = nullptr;
    BlockHeader* large_free_head = nullptr;
    std::size_t large_cached_bytes = 0;

    std::atomic<std::uint64_t> total_allocations{0};
    std::atomic<std::uint64_t> total_deallocations{0};
    std::atomic<std::uint64_t> live_allocations{0};
    std::atomic<std::uint64_t> live_bytes{0};
    std::atomic<std::uint64_t> peak_live_bytes{0};
    std::atomic<std::uint64_t> mapped_bytes{0};
    std::atomic<std::uint64_t> peak_mapped_bytes{0};
};


Allocator::Impl::ThreadCache::~ThreadCache() {
    if (owner != nullptr) {
        owner->unregister_cache(this);
    }
}

Allocator::Allocator(AllocatorConfig config)
    : impl_(std::make_unique<Impl>(this, config)) {}

Allocator::~Allocator() = default;

void* Allocator::allocate(std::size_t size) {
    return impl_->allocate(size);
}

void* Allocator::allocate_zeroed(std::size_t count, std::size_t size) {
    if (count != 0 && size > std::numeric_limits<std::size_t>::max() / count) {
        throw std::bad_array_new_length();
    }
    const std::size_t total = count * size;
    void* ptr = impl_->allocate(total);
    std::memset(ptr, 0, total == 0 ? 1 : total);
    return ptr;
}

void* Allocator::reallocate(void* ptr, std::size_t new_size) {
    if (ptr == nullptr) {
        return allocate(new_size);
    }
    if (new_size == 0) {
        deallocate(ptr);
        return nullptr;
    }
    auto* header = static_cast<Impl::BlockHeader*>(ptr) - 1;
    if (header->magic != kAllocatedMagic || header->allocator != this) {
        throw std::invalid_argument("reallocate received a foreign or invalid pointer");
    }
    const std::size_t old_size = header->requested;
    if (new_size <= header->capacity) {
        impl_->update_in_place(header, new_size);
        return ptr;
    }
    void* replacement = allocate(new_size);
    std::memcpy(replacement, ptr, std::min(old_size, new_size));
    deallocate(ptr);
    return replacement;
}

void Allocator::deallocate(void* ptr) noexcept {
    impl_->deallocate(ptr);
}

AllocatorStats Allocator::stats() const noexcept {
    AllocatorStats result;
    result.total_allocations = impl_->total_allocations.load(std::memory_order_relaxed);
    result.total_deallocations = impl_->total_deallocations.load(std::memory_order_relaxed);
    result.live_allocations = impl_->live_allocations.load(std::memory_order_relaxed);
    result.live_bytes = impl_->live_bytes.load(std::memory_order_relaxed);
    result.peak_live_bytes = impl_->peak_live_bytes.load(std::memory_order_relaxed);
    result.mapped_bytes = impl_->mapped_bytes.load(std::memory_order_relaxed);
    result.peak_mapped_bytes = impl_->peak_mapped_bytes.load(std::memory_order_relaxed);
    return result;
}

} // namespace memory_allocator
