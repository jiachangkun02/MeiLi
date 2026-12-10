#pragma once

#include "media/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace media {

inline constexpr std::uint32_t pcm_sample_rate_hz = 48'000;
inline constexpr std::size_t max_pcm_samples = 960;
inline constexpr std::uint32_t max_i420_width = 1280;
inline constexpr std::uint32_t max_i420_height = 720;
inline constexpr std::size_t max_i420_bytes = max_i420_width * max_i420_height * 3 / 2;

struct FrameMeta {
  std::uint64_t sequence = 0;
  std::optional<Microseconds> pts;
  std::optional<Microseconds> duration;
  std::uint64_t dropped_before = 0;
};

struct AudioFrame {
  AudioFrame() = default;
  AudioFrame(AudioFrame&&) noexcept = default;
  AudioFrame& operator=(AudioFrame&&) noexcept = default;
  AudioFrame(const AudioFrame&) = delete;
  AudioFrame& operator=(const AudioFrame&) = delete;

  FrameMeta meta;
  std::uint32_t sample_rate_hz = pcm_sample_rate_hz;
  std::uint32_t channels = 1;
  std::vector<std::int16_t> samples;
};

struct VideoPlane {
  std::size_t stride = 0;
  std::vector<std::uint8_t> bytes;
};

struct VideoFrame {
  VideoFrame() = default;
  VideoFrame(VideoFrame&&) noexcept = default;
  VideoFrame& operator=(VideoFrame&&) noexcept = default;
  VideoFrame(const VideoFrame&) = delete;
  VideoFrame& operator=(const VideoFrame&) = delete;

  FrameMeta meta;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::array<VideoPlane, 3> planes_i420;
};

[[nodiscard]] Status validate_frame(const AudioFrame& frame);
[[nodiscard]] Status validate_frame(const VideoFrame& frame);
std::size_t payload_bytes(const AudioFrame& checked_frame) noexcept;
std::size_t payload_bytes(const VideoFrame& checked_frame) noexcept;

}  // namespace media
