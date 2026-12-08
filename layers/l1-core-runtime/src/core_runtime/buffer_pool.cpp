#include "core_runtime/buffer_pool.hpp"

#include <boost/pool/simple_segregated_storage.hpp>

#include <algorithm>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace meili::runtime {

struct BufferLease::State {
    State(std::size_t size, std::size_t stride, std::size_t total)
        : block_size(size), storage(std::make_unique_for_overwrite<std::byte[]>(total)) {
        free_blocks.add_block(storage.get(), total, stride);
    }

    const std::size_t block_size;
    std::unique_ptr<std::byte[]> storage;
    boost::simple_segregated_storage<std::size_t> free_blocks;
    std::mutex mutex;
};

BufferPool::BufferPool(std::size_t block_size, std::size_t block_count) {
    if (block_size == 0 || block_count == 0) {
        throw std::invalid_argument("BufferPool dimensions must be positive");
    }
    // Boost stores a next pointer in a free block, so each stride must be a
    // nonzero multiple of sizeof(void*). Keep all pointer differences representable.
    constexpr auto quantum = sizeof(void*);
    constexpr auto limit = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
    const auto padding = (quantum - block_size % quantum) % quantum;
    if (block_size > limit - padding) throw std::length_error("BufferPool block is too large");
    const auto stride = block_size + padding;
    if (block_count > limit / stride) throw std::length_error("BufferPool capacity is too large");
    state_ = std::make_shared<BufferLease::State>(block_size, stride, stride * block_count);
}

std::optional<BufferLease> BufferPool::try_acquire() {
    std::byte* block;
    {
        std::lock_guard lock(state_->mutex);
        if (state_->free_blocks.empty()) return std::nullopt;
        block = static_cast<std::byte*>(state_->free_blocks.malloc());
    }
    std::fill_n(block, state_->block_size, std::byte{});
    return BufferLease{state_, block};
}

BufferLease::BufferLease(std::shared_ptr<State> state, std::byte* block) noexcept
    : state_(std::move(state)), block_(block) {}

BufferLease::~BufferLease() {
    if (state_) {
        std::lock_guard lock(state_->mutex);
        state_->free_blocks.free(block_);
    }
}

BufferLease& BufferLease::operator=(BufferLease&& other) noexcept {
    BufferLease incoming{std::move(other)};
    state_.swap(incoming.state_);
    std::swap(block_, incoming.block_);
    return *this;  // The temporary returns our previous block to its original pool.
}

std::span<std::byte> BufferLease::bytes() noexcept {
    return state_ ? std::span{block_, state_->block_size} : std::span<std::byte>{};
}

std::span<const std::byte> BufferLease::bytes() const noexcept {
    return state_ ? std::span<const std::byte>{block_, state_->block_size} : std::span<const std::byte>{};
}

}  // namespace meili::runtime
