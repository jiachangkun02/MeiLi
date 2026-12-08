#include "core_runtime/buffer_pool.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using meili::runtime::BufferLease;
using meili::runtime::BufferPool;
using std::byte;

static_assert(!std::is_copy_constructible_v<BufferLease>);
static_assert(!std::is_copy_assignable_v<BufferLease>);
static_assert(std::is_nothrow_move_constructible_v<BufferLease>);
static_assert(std::is_nothrow_move_assignable_v<BufferLease>);

TEST(buffer_pool, rejects_invalid_dimensions_before_allocation) {
    EXPECT_THROW((BufferPool{0, 4}), std::invalid_argument);
    EXPECT_THROW((BufferPool{4, 0}), std::invalid_argument);
    EXPECT_THROW((BufferPool{std::numeric_limits<std::size_t>::max() / 2 + 1, 2}), std::length_error);
    EXPECT_THROW((BufferPool{std::numeric_limits<std::size_t>::max(), 1}), std::length_error);
    const auto max_span = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
    EXPECT_THROW((BufferPool{1, max_span / sizeof(void*) + 1}), std::length_error);
}

TEST(buffer_pool, tiny_and_odd_blocks_keep_exact_extent_and_aligned_independent_slots) {
    for (const std::size_t size : {1u, 3u, 9u, 17u}) {
        SCOPED_TRACE(size);
        BufferPool pool{size, 5};
        std::vector<BufferLease> held;
        for (std::size_t i = 0; i < 5; ++i) {
            auto lease = pool.try_acquire();
            ASSERT_TRUE(lease);
            auto bytes = lease->bytes();
            ASSERT_EQ(bytes.size(), size);
            EXPECT_EQ(reinterpret_cast<std::uintptr_t>(bytes.data()) % alignof(void*), 0u);
            std::ranges::fill(bytes, static_cast<byte>(i + 1));
            held.push_back(std::move(*lease));
        }
        ASSERT_FALSE(pool.try_acquire());
        for (std::size_t i = 0; i < held.size(); ++i) {
            const auto marker = static_cast<byte>(i + 1);
            EXPECT_TRUE(std::ranges::all_of(held[i].bytes(), [marker](byte b) { return b == marker; }));
        }
    }
}

TEST(buffer_pool, leases_distinct_blocks_and_reuses_only_returned_storage) {
    BufferPool pool{7, 2};
    auto first = pool.try_acquire();
    auto second = pool.try_acquire();
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    ASSERT_EQ(first->bytes().size(), 7u);
    ASSERT_EQ(second->bytes().size(), 7u);
    EXPECT_FALSE(pool.try_acquire());
    EXPECT_TRUE(std::ranges::all_of(first->bytes(), [](byte b) { return b == byte{}; }));
    std::ranges::fill(first->bytes(), byte{0x13});
    std::ranges::fill(second->bytes(), byte{0x57});
    const auto* address = first->bytes().data();
    first.reset();

    auto reused = pool.try_acquire();
    ASSERT_TRUE(reused);
    EXPECT_EQ(reused->bytes().data(), address);
    EXPECT_TRUE(std::ranges::all_of(reused->bytes(), [](byte b) { return b == byte{}; }));
    EXPECT_TRUE(std::ranges::all_of(second->bytes(), [](byte b) { return b == byte{0x57}; }));
    EXPECT_FALSE(pool.try_acquire());
}

TEST(buffer_pool, move_assignment_returns_old_slot_to_its_own_pool_once) {
    BufferPool source{4, 1};
    BufferPool destination{5, 1};
    auto a = source.try_acquire();
    auto b = destination.try_acquire();
    ASSERT_TRUE(a);
    ASSERT_TRUE(b);
    const auto address = a->bytes().data();
    a->bytes().back() = byte{0x62};
    *b = std::move(*a);
    EXPECT_TRUE(a->bytes().empty());
    a.reset();
    auto& same_lease = *b;
    *b = std::move(same_lease);
    EXPECT_FALSE(source.try_acquire());
    ASSERT_EQ(std::as_const(*b).bytes().size(), 4u);
    EXPECT_EQ(std::as_const(*b).bytes().back(), byte{0x62});
    EXPECT_EQ(b->bytes().data(), address);
    auto returned = destination.try_acquire();
    ASSERT_TRUE(returned);
    EXPECT_FALSE(destination.try_acquire());
    b.reset();
    auto source_returned = source.try_acquire();
    ASSERT_TRUE(source_returned);
    EXPECT_FALSE(source.try_acquire());
}

TEST(buffer_pool, moved_lease_outlives_pool_and_retains_bytes_on_another_thread) {
    std::optional<BufferLease> lease;
    const std::array expected{byte{0x01}, byte{0xff}, byte{0x00}, byte{0xa4}};
    {
        BufferPool pool{expected.size(), 1};
        lease = pool.try_acquire();
        ASSERT_TRUE(lease);
        ASSERT_EQ(lease->bytes().size(), expected.size());
        std::ranges::copy(expected, lease->bytes().begin());
    }

    std::jthread reader([block = std::move(*lease), expected] {
        EXPECT_TRUE(std::ranges::equal(block.bytes(), expected));
    });
    EXPECT_TRUE(lease->bytes().empty());
}

TEST(buffer_pool, contending_threads_share_a_fixed_capacity) {
    constexpr std::size_t workers = 6;
    constexpr std::size_t capacity = 2;
    BufferPool pool{17, capacity};
    std::array<std::optional<BufferLease>, workers> held;
    std::barrier start{static_cast<std::ptrdiff_t>(workers)};
    std::vector<std::jthread> threads;
    for (std::size_t i = 0; i < workers; ++i) {
        threads.emplace_back([&, i] {
            start.arrive_and_wait();
            held[i] = pool.try_acquire();
            if (held[i]) {
                std::ranges::fill(held[i]->bytes(), static_cast<byte>(i + 1));
            }
        });
    }
    threads.clear(); // Join before reading any of the acquired blocks.

    std::size_t acquired = 0;
    for (std::size_t i = 0; i < workers; ++i) {
        if (held[i]) {
            ++acquired;
            const auto marker = static_cast<byte>(i + 1);
            EXPECT_TRUE(std::ranges::all_of(held[i]->bytes(), [marker](byte b) { return b == marker; }));
        }
    }
    EXPECT_EQ(acquired, capacity);
    EXPECT_FALSE(pool.try_acquire());

    for (auto& lease : held) {
        threads.emplace_back([block = std::move(lease)]() mutable { block.reset(); });
    }
    threads.clear();
    auto first = pool.try_acquire();
    auto second = pool.try_acquire();
    EXPECT_TRUE(first);
    EXPECT_TRUE(second);
    EXPECT_FALSE(pool.try_acquire());
}

}  // namespace
