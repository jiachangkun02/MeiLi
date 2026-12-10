#pragma once

#include "media/audio_resampler.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace media {

// One ordered, mono signed-16 PCM stream. The caller serializes all calls.
// push() borrows its input. Returned 20 ms frames own their samples. Only
// flush() can return a partial final frame.
class SpeechFramer {
public:
    using Frames = std::vector<std::vector<std::int16_t>>;
    // Frame size in the default recognition mode.
    static constexpr std::size_t samples_per_frame = 320;

    // 48 kHz capture to 16 kHz recognition input. push accepts up to 960 samples.
    SpeechFramer();

    // 8..192 kHz model output to 48 kHz playback. push accepts up to one second.
    // Throws std::invalid_argument for sample rates outside the inclusive range.
    [[nodiscard]] static SpeechFramer for_playback(std::uint32_t input_rate_hz);

    // 16 kHz recognition-format input to 24 kHz model audio. push accepts up to one second.
    [[nodiscard]] static SpeechFramer for_realtime_input();

    [[nodiscard]] Result<Frames> push(std::span<const std::int16_t> input);
    [[nodiscard]] Result<Frames> flush();

private:
    SpeechFramer(std::uint32_t input_rate_hz, std::uint32_t output_rate_hz, std::size_t input_limit);

    enum class State { open, drained, failed };
    [[nodiscard]] Result<Frames> collect(std::span<const std::int16_t> input, bool final);

    const std::size_t input_limit_;
    AudioResampler resampler_;
    std::vector<std::int16_t> pending_;
    const std::size_t frame_size_;
    State state_ = State::open;
};

} // namespace media
