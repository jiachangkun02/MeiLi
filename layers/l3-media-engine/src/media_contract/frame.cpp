#include "media/frame.hpp"

#include "i420_layout.hpp"

namespace media {
namespace {
Status check_time(const FrameMeta& meta) {
    if (meta.duration && meta.duration->count() <= 0)
        return Error{ErrorCode::invalid_frame, "duration must be positive"};
    return ok();
}
}  // namespace

Status validate_frame(const AudioFrame& frame) {
    if (frame.sample_rate_hz != pcm_sample_rate_hz || frame.channels != 1)
        return Error{ErrorCode::unsupported_format, "expected 48 kHz mono PCM"};
    if (frame.samples.empty())
        return Error{ErrorCode::invalid_frame, "empty PCM frame"};
    if (frame.samples.size() > max_pcm_samples)
        return Error{ErrorCode::unsupported_format, "PCM frame exceeds 960 samples"};
    if (auto time = check_time(frame.meta); std::holds_alternative<Error>(time))
        return time;
    // Adjacent integer timestamps may round a fractional sample duration either way.
    if (frame.meta.duration) {
        const auto scaled = static_cast<std::int64_t>(frame.samples.size()) * 1000000;
        const auto actual = frame.meta.duration->count();
        if (actual < scaled / pcm_sample_rate_hz || actual > (scaled + pcm_sample_rate_hz - 1) / pcm_sample_rate_hz)
            return Error{ErrorCode::invalid_frame, "duration disagrees with PCM sample count"};
    }
    return ok();
}

Status validate_frame(const VideoFrame& frame) {
    std::array<detail::PlaneLayout, 3> planes;
    for (std::size_t index = 0; index < planes.size(); ++index) {
        const auto& plane = frame.planes_i420[index];
        planes[index] = {plane.stride, plane.bytes.size(), plane.bytes.capacity()};
    }
    auto layout = detail::validate_i420_layout(frame.width, frame.height, planes);
    if (std::holds_alternative<Error>(layout)) return layout;
    return check_time(frame.meta);
}

std::size_t payload_bytes(const AudioFrame& frame) noexcept {
    return frame.samples.capacity() * sizeof(std::int16_t);
}

std::size_t payload_bytes(const VideoFrame& frame) noexcept {
    std::size_t bytes = 0;
    for (const auto& plane : frame.planes_i420) bytes += plane.bytes.capacity();
    return bytes;
}
}  // namespace media
