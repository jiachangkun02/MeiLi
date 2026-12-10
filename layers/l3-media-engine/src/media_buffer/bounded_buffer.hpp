#pragma once

#include "media/port.hpp"
#include "media/queue_stats.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>

namespace media {

enum class OverflowPolicy { wait, drop_oldest };
enum class BufferSide { ingress, egress };

struct BufferLimits {
    std::size_t frames;
    std::size_t payload_bytes;
    std::optional<Microseconds> audio_time;
};

template<class Frame>
constexpr BufferLimits default_buffer_limits() {
    if constexpr (std::is_same_v<Frame, AudioFrame>) {
        constexpr std::size_t frame_limit = 5;
        return {frame_limit, frame_limit * max_pcm_samples * sizeof(std::int16_t), Microseconds{100'000}};
    } else {
        static_assert(std::is_same_v<Frame, VideoFrame>);
        constexpr std::size_t frame_limit = 2;
        return {frame_limit, frame_limit * max_i420_bytes, std::nullopt};
    }
}

struct EnqueueAck {
    std::uint64_t sequence;
    std::uint64_t evicted;
};

template<class Frame>
class BoundedBuffer {
public:
    ~BoundedBuffer();

    [[nodiscard]] static Result<std::unique_ptr<BoundedBuffer>> create(
        BufferSide side, OverflowPolicy policy, BufferLimits limits);

    [[nodiscard]] Result<EnqueueAck> try_push(Frame frame);
    [[nodiscard]] Result<EnqueueAck> push(Frame frame, Operation op);
    [[nodiscard]] ReadResult<Frame> read(Operation op);
    // True when every accepted frame is still readable or was already consumed.
    bool seal();
    void abort();
    void fail(Error error);
    [[nodiscard]] std::optional<Error> failure() const;
    [[nodiscard]] QueueStats stats() const;

private:
    enum class State { open, sealed, ended, aborted, failed };

    struct Weight {
        std::size_t bytes;
        std::size_t samples;
    };

    struct Entry {
        Frame frame;
        Weight weight;
        Deadline enqueued_at;
    };

    struct Storage;

    BoundedBuffer(BufferSide side, OverflowPolicy policy, BufferLimits limits,
                  std::optional<std::uint64_t> sample_limit);
    [[nodiscard]] Result<EnqueueAck> enqueue(Frame frame, OverflowPolicy policy, Operation op);
    [[nodiscard]] Result<Weight> measure(const Frame& frame) const;
    [[nodiscard]] bool fits(Weight weight) const;
    [[nodiscard]] std::optional<Error> write_terminal_error() const;
    [[nodiscard]] Entry pop_front();
    void purge();

    const BufferSide side_;
    const OverflowPolicy policy_;
    const BufferLimits limits_;
    const std::optional<std::uint64_t> sample_limit_;
    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    std::unique_ptr<Storage> storage_;
    State state_ = State::open;
    std::optional<Error> failure_;
    QueueStats stats_{};
    std::uint64_t queued_samples_ = 0;
    std::uint64_t pending_drops_ = 0;
    std::optional<std::uint64_t> last_sequence_;
    std::optional<Microseconds> last_pts_;
};

extern template class BoundedBuffer<AudioFrame>;
extern template class BoundedBuffer<VideoFrame>;

}  // namespace media
