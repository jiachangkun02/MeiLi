#pragma once

#include "media/frame.hpp"

#include <memory>
#include <span>

namespace media {

struct OpusPacket {
    FrameMeta meta;
    std::vector<std::uint8_t> payload;
};

// Stateful, single-stream codecs. Serialize calls on the same instance.
class OpusEncoder {
public:
    [[nodiscard]] static Result<std::unique_ptr<OpusEncoder>> create(int bitrate_bps = 32000);
    ~OpusEncoder();
    OpusEncoder(const OpusEncoder&) = delete;
    OpusEncoder& operator=(const OpusEncoder&) = delete;
    [[nodiscard]] Result<OpusPacket> encode(const AudioFrame& pcm);

private:
    struct Impl;
    explicit OpusEncoder(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

class OpusDecoder {
public:
    [[nodiscard]] static Result<std::unique_ptr<OpusDecoder>> create();
    ~OpusDecoder();
    OpusDecoder(const OpusDecoder&) = delete;
    OpusDecoder& operator=(const OpusDecoder&) = delete;
    [[nodiscard]] Result<AudioFrame> decode(std::span<const std::uint8_t> payload, FrameMeta meta = {});
    [[nodiscard]] Result<AudioFrame> conceal(std::size_t missing_samples, FrameMeta meta = {});

private:
    struct Impl;
    explicit OpusDecoder(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// G.711 operates on 8 kHz mono samples. Use the resampler at a 48 kHz frame boundary.
// One 20 ms PCMU payload contains 160 bytes.
[[nodiscard]] Result<std::vector<std::uint8_t>> encode_pcmu(std::span<const std::int16_t> pcm_8khz);
[[nodiscard]] Result<std::vector<std::int16_t>> decode_pcmu(std::span<const std::uint8_t> payload);

} // namespace media
