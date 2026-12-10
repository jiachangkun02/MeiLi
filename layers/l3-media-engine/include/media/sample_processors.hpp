#pragma once

#include "media/port.hpp"

#include <algorithm>
#include <utility>

namespace media {

class HalfGain final : public Processor<AudioFrame> {
 public:
  [[nodiscard]] Result<std::optional<AudioFrame>> process(AudioFrame frame, Operation op) override {
    if (op.stop.stop_requested()) {
      return Error{ErrorCode::operation_aborted, "half gain interrupted"};
    }
    if (Clock::now() >= op.deadline) {
      return Error{ErrorCode::deadline_exceeded, "half gain deadline"};
    }
    for (auto& sample : frame.samples) {
      sample = static_cast<std::int16_t>(sample / 2);
    }
    return std::optional<AudioFrame>(std::move(frame));
  }
};

class Brighten final : public Processor<VideoFrame> {
 public:
  [[nodiscard]] Result<std::optional<VideoFrame>> process(VideoFrame frame, Operation op) override {
    if (op.stop.stop_requested()) {
      return Error{ErrorCode::operation_aborted, "brightening interrupted"};
    }
    if (Clock::now() >= op.deadline) {
      return Error{ErrorCode::deadline_exceeded, "brightening deadline"};
    }
    auto status = validate_frame(frame);
    if (auto* error = std::get_if<Error>(&status)) {
      return std::move(*error);
    }
    auto& y = frame.planes_i420[0];
    for (std::size_t row = 0; row < frame.height; ++row) {
      for (std::size_t column = 0; column < frame.width; ++column) {
        auto& pixel = y.bytes[row * y.stride + column];
        pixel = static_cast<std::uint8_t>(std::min<int>(pixel + 32, 235));
      }
    }
    return std::optional<VideoFrame>(std::move(frame));
  }
};

}  // namespace media
