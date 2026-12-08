#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>

namespace meili::runtime {

class BufferPool;

class BufferLease {
public:
    ~BufferLease();
    BufferLease(BufferLease&&) noexcept = default;
    BufferLease& operator=(BufferLease&& other) noexcept;
    BufferLease(const BufferLease&) = delete;
    BufferLease& operator=(const BufferLease&) = delete;

    // Borrowed until this block is returned. A moved-from lease gives an empty view.
    [[nodiscard]] std::span<std::byte> bytes() noexcept;
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept;

private:
    friend class BufferPool;
    struct State;
    BufferLease(std::shared_ptr<State> state, std::byte* block) noexcept;

    std::shared_ptr<State> state_;
    std::byte* block_;
};

class BufferPool {
public:
    // Positive dimensions. Blocks are preallocated and aligned for a pointer.
    BufferPool(std::size_t block_size, std::size_t block_count);
    BufferPool(const BufferPool&) = delete;
    BufferPool& operator=(const BufferPool&) = delete;

    // Thread-safe. Returns a zeroed block, or nullopt if all blocks are leased.
    // A lease can outlive its pool and may be returned on any thread.
    [[nodiscard]] std::optional<BufferLease> try_acquire();

private:
    std::shared_ptr<BufferLease::State> state_;
};

}  // namespace meili::runtime
