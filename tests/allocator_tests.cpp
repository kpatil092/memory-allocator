#include "memory_allocator/allocator.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <random>
#include <thread>
#include <vector>

namespace {
int failures = 0;

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::cerr << "FAIL " << __FILE__ << ':' << __LINE__ << " - " #condition << '\n'; \
        ++failures; \
    } \
} while (false)

void test_basic_sizes_and_alignment() {
    memory_allocator::Allocator allocator;
    const std::array<std::size_t, 18> sizes = {
        1, 7, 16, 17, 31, 32, 63, 64, 95, 96, 127, 128,
        255, 256, 1024, 4096, 4097, 16384
    };
    for (const auto size : sizes) {
        auto* ptr = static_cast<unsigned char*>(allocator.allocate(size));
        CHECK(ptr != nullptr);
        CHECK(reinterpret_cast<std::uintptr_t>(ptr) % alignof(std::max_align_t) == 0);
        std::memset(ptr, 0xA5, size);
        for (std::size_t i = 0; i < size; ++i) CHECK(ptr[i] == 0xA5);
        allocator.deallocate(ptr);
    }
    CHECK(allocator.stats().live_allocations == 0);
    CHECK(allocator.stats().live_bytes == 0);
}

void test_zeroed_and_reallocate() {
    memory_allocator::Allocator allocator;
    auto* zeroed = static_cast<unsigned char*>(allocator.allocate_zeroed(128, 3));
    CHECK(zeroed != nullptr);
    for (std::size_t i = 0; i < 384; ++i) CHECK(zeroed[i] == 0);

    auto* small = static_cast<unsigned char*>(allocator.allocate(40));
    for (std::size_t i = 0; i < 40; ++i) small[i] = static_cast<unsigned char>(i + 1);
    auto* same_class = static_cast<unsigned char*>(allocator.reallocate(small, 45));
    CHECK(same_class == small);
    auto* same_class_shrunk = static_cast<unsigned char*>(allocator.reallocate(same_class, 32));
    CHECK(same_class_shrunk == small);
    for (std::size_t i = 0; i < 32; ++i) CHECK(same_class_shrunk[i] == static_cast<unsigned char>(i + 1));
    allocator.deallocate(same_class_shrunk);

    auto* data = static_cast<unsigned char*>(allocator.allocate(40));
    for (std::size_t i = 0; i < 40; ++i) data[i] = static_cast<unsigned char>(i);
    auto* grown = static_cast<unsigned char*>(allocator.reallocate(data, 5000));
    CHECK(grown != nullptr);
    for (std::size_t i = 0; i < 40; ++i) CHECK(grown[i] == static_cast<unsigned char>(i));
    auto* shrunk = static_cast<unsigned char*>(allocator.reallocate(grown, 120));
    CHECK(shrunk == grown); // Large mappings can shrink in place within capacity.
    allocator.deallocate(shrunk);
    allocator.deallocate(zeroed);
    CHECK(allocator.stats().live_allocations == 0);
    CHECK(allocator.stats().live_bytes == 0);
}

void test_randomized_reuse() {
    memory_allocator::Allocator allocator({4, 64 * 1024});
    struct Entry { unsigned char* ptr; std::size_t size; unsigned char value; };
    std::vector<Entry> live;
    std::mt19937_64 rng(0xC0FFEEULL);
    for (int step = 0; step < 30000; ++step) {
        if (live.empty() || (rng() % 100) < 62) {
            const std::size_t size = 1 + static_cast<std::size_t>(rng() % 7000);
            auto* ptr = static_cast<unsigned char*>(allocator.allocate(size));
            const auto value = static_cast<unsigned char>(rng() & 0xFFU);
            std::memset(ptr, value, size);
            live.push_back({ptr, size, value});
        } else {
            const std::size_t index = static_cast<std::size_t>(rng() % live.size());
            const auto entry = live[index];
            for (std::size_t i = 0; i < entry.size; ++i) CHECK(entry.ptr[i] == entry.value);
            allocator.deallocate(entry.ptr);
            live[index] = live.back();
            live.pop_back();
        }
    }
    for (const auto& entry : live) {
        for (std::size_t i = 0; i < entry.size; ++i) CHECK(entry.ptr[i] == entry.value);
        allocator.deallocate(entry.ptr);
    }
    const auto stats = allocator.stats();
    CHECK(stats.live_allocations == 0);
    CHECK(stats.live_bytes == 0);
    CHECK(stats.total_allocations == stats.total_deallocations);
}

void test_cross_thread_free() {
    memory_allocator::Allocator allocator({8, 64 * 1024});
    constexpr std::size_t count = 20000;
    std::vector<void*> pointers(count);
    std::thread producer([&] {
        for (std::size_t i = 0; i < count; ++i) {
            pointers[i] = allocator.allocate(24 + (i % 200));
        }
    });
    producer.join();
    std::thread consumer([&] {
        for (void* ptr : pointers) allocator.deallocate(ptr);
    });
    consumer.join();
    CHECK(allocator.stats().live_allocations == 0);
    CHECK(allocator.stats().live_bytes == 0);
}

void test_multithreaded_stress() {
    memory_allocator::Allocator allocator({8, 64 * 1024});
    constexpr std::size_t thread_count = 8;
    constexpr std::size_t operations = 12000;
    std::atomic<bool> okay{true};
    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < thread_count; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(1234 + t);
            struct Item { unsigned char* p; std::size_t n; unsigned char v; };
            std::vector<Item> items;
            for (std::size_t i = 0; i < operations; ++i) {
                if (items.empty() || (rng() % 100) < 60) {
                    const std::size_t n = 1 + static_cast<std::size_t>(rng() % 2048);
                    auto* p = static_cast<unsigned char*>(allocator.allocate(n));
                    const auto v = static_cast<unsigned char>(rng() & 0xFFU);
                    std::memset(p, v, n);
                    items.push_back({p, n, v});
                } else {
                    const std::size_t ix = static_cast<std::size_t>(rng() % items.size());
                    const auto item = items[ix];
                    if (!std::all_of(item.p, item.p + item.n,
                                     [v = item.v](unsigned char x) { return x == v; })) {
                        okay.store(false, std::memory_order_relaxed);
                    }
                    allocator.deallocate(item.p);
                    items[ix] = items.back();
                    items.pop_back();
                }
            }
            for (const auto& item : items) {
                if (!std::all_of(item.p, item.p + item.n,
                                 [v = item.v](unsigned char x) { return x == v; })) {
                    okay.store(false, std::memory_order_relaxed);
                }
                allocator.deallocate(item.p);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(okay.load());
    CHECK(allocator.stats().live_allocations == 0);
    CHECK(allocator.stats().live_bytes == 0);
}

void test_large_mapping_cache_and_disabled_baseline() {
    {
        memory_allocator::Allocator allocator({2, 64 * 1024, true});
        void* first = allocator.allocate(128 * 1024);
        const auto mapped_before_free = allocator.stats().mapped_bytes;
        allocator.deallocate(first);
        CHECK(allocator.stats().mapped_bytes == mapped_before_free);
        void* second = allocator.allocate(128 * 1024);
        CHECK(second == first);
        allocator.deallocate(second);
        CHECK(allocator.stats().live_allocations == 0);
        CHECK(allocator.stats().live_bytes == 0);
    }
    {
        memory_allocator::Allocator allocator({2, 64 * 1024, false});
        void* pointer = allocator.allocate(128 * 1024);
        const auto mapped_before_free = allocator.stats().mapped_bytes;
        allocator.deallocate(pointer);
        CHECK(allocator.stats().mapped_bytes < mapped_before_free);
        CHECK(allocator.stats().live_allocations == 0);
    }
}

void test_thread_cache_reuse_and_allocator_lifecycle() {
    // Same-thread deallocation should populate the local magazine and make the
    // most recently freed block immediately reusable on the next allocation.
    for (int round = 0; round < 4; ++round) {
        memory_allocator::Allocator allocator({4, 64 * 1024});
        void* first = allocator.allocate(48);
        allocator.deallocate(first);
        void* reused = allocator.allocate(48);
        CHECK(reused == first);
        allocator.deallocate(reused);

        // A worker's thread-local cache must flush on thread exit. The allocator
        // remains alive until join, satisfying the documented lifetime contract.
        std::thread worker([&] {
            for (std::size_t i = 0; i < 4096; ++i) {
                void* pointer = allocator.allocate(64 + (i % 128));
                allocator.deallocate(pointer);
            }
        });
        worker.join();
        CHECK(allocator.stats().live_allocations == 0);
        CHECK(allocator.stats().live_bytes == 0);
    }
}

void test_overflow_rejected() {
    memory_allocator::Allocator allocator;
    bool threw = false;
    try {
        (void)allocator.allocate_zeroed(std::numeric_limits<std::size_t>::max(), 2);
    } catch (const std::bad_array_new_length&) {
        threw = true;
    }
    CHECK(threw);
}

} // namespace

int main() {
    test_basic_sizes_and_alignment();
    test_zeroed_and_reallocate();
    test_randomized_reuse();
    test_cross_thread_free();
    test_multithreaded_stress();
    test_large_mapping_cache_and_disabled_baseline();
    test_thread_cache_reuse_and_allocator_lifecycle();
    test_overflow_rejected();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return 1;
    }
    std::cout << "All allocator tests passed.\n";
    return 0;
}
