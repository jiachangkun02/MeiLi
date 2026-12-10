#pragma once

#include "media/port.hpp"
#include "media/queue_stats.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace media {

struct LocalPortLimits {
    std::size_t frames;
    std::size_t payload_bytes;
    std::optional<Microseconds> audio_time;
};

template <class F> struct BorrowedFrame;

template <> struct BorrowedFrame<AudioFrame> {
    FrameMeta meta;
    std::uint32_t sample_rate_hz = pcm_sample_rate_hz;
    std::uint32_t channels = 1;
    std::span<const std::int16_t> samples;
};

struct BorrowedVideoPlane {
    std::size_t stride = 0;
    std::span<const std::uint8_t> bytes;
};

template <> struct BorrowedFrame<VideoFrame> {
    FrameMeta meta;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::array<BorrowedVideoPlane, 3> planes_i420;
};

template <class F> class InputFeeder {
public:
    virtual ~InputFeeder() = default;
    [[nodiscard]] virtual Status submit(F frame) = 0;
    // All bytes are copied before a successful call returns.
    [[nodiscard]] virtual Status submit_copy(BorrowedFrame<F> frame) = 0;
    virtual void seal() noexcept = 0;
    virtual void fail(Error error) = 0;
    // Local factories always provide a snapshot. Custom endpoints can omit it.
    [[nodiscard]] virtual std::optional<QueueStats> stats() const { return std::nullopt; }
};

template <class F> class OutputReader {
public:
    virtual ~OutputReader() = default;
    // A single reader owns consumption of this output queue.
    [[nodiscard]] virtual ReadResult<F> read(Operation op = {}) = 0;
    // Local factories always provide a snapshot. Custom endpoints can omit it.
    [[nodiscard]] virtual std::optional<QueueStats> stats() const { return std::nullopt; }
};

template <class F> struct LocalInput {
    std::unique_ptr<InputFeeder<F>> feeder;
    std::unique_ptr<FrameSource<F>> source;
};

template <class F> struct LocalOutput {
    std::unique_ptr<FrameSink<F>> sink;
    std::unique_ptr<OutputReader<F>> reader;
};

// These factories support AudioFrame and VideoFrame. Input can be prepared before open().
template <class F> [[nodiscard]] Result<LocalInput<F>> make_local_input(
    std::optional<LocalPortLimits> limits = {});

template <class F> [[nodiscard]] Result<LocalOutput<F>> make_local_output(
    std::optional<LocalPortLimits> limits = {});

}  // namespace media
