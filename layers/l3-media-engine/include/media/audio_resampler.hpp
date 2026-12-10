#pragma once

#include "media/error.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace media {

// One mono S16 stream. Calls are serialized by its owner. Filtered output may
// lag behind input, so append the result of flush() at end of stream.
class AudioResampler {
public:
    AudioResampler(std::uint32_t input_hz, std::uint32_t output_hz);
    ~AudioResampler();
    AudioResampler(const AudioResampler&) = delete;
    AudioResampler& operator=(const AudioResampler&) = delete;

    [[nodiscard]] Result<std::vector<std::int16_t>> push(std::span<const std::int16_t> samples);
    [[nodiscard]] Result<std::vector<std::int16_t>> flush();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace media
