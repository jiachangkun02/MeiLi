#pragma once

#include "media/frame.hpp"
#include <memory>
#include <optional>
#include <span>

namespace media {

struct Vp8Packet {
    FrameMeta meta;
    std::vector<std::uint8_t> bytes;
    bool keyframe = false;
};

// Stateful VP8 elementary stream. Serialize operations on each codec instance.
class Vp8Encoder {
public:
    Vp8Encoder();
    ~Vp8Encoder();
    Vp8Encoder(const Vp8Encoder&) = delete;
    Vp8Encoder& operator=(const Vp8Encoder&) = delete;

    [[nodiscard]] Result<Vp8Packet> encode(const VideoFrame& frame, bool force_keyframe = false);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class Vp8Decoder {
public:
    Vp8Decoder();
    ~Vp8Decoder();
    Vp8Decoder(const Vp8Decoder&) = delete;
    Vp8Decoder& operator=(const Vp8Decoder&) = delete;

    // Consume one complete access unit. An invisible reference advances the
    // decoder but produces no display frame.
    [[nodiscard]] Result<std::optional<VideoFrame>> decode_next(std::span<const std::uint8_t> packet, FrameMeta meta = {});
    // Frame-only convenience. An invisible reference is consumed and returns
    // ErrorCode::no_output. Continue with the next access unit in either API.
    [[nodiscard]] Result<VideoFrame> decode(std::span<const std::uint8_t> packet, FrameMeta meta = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace media
