#pragma once

#include "media/frame.hpp"

#include <limits>

namespace media::detail {

struct PlaneLayout {
    std::size_t stride;
    std::size_t size;
    std::size_t allocated_bytes;
};

inline Status validate_i420_layout(std::uint32_t width, std::uint32_t height,
                                   const std::array<PlaneLayout, 3>& planes) {
    if (!width || !height || width % 2 || height % 2)
        return Error{ErrorCode::invalid_frame, "I420 dimensions must be positive and even"};
    if (width > max_i420_width || height > max_i420_height)
        return Error{ErrorCode::unsupported_format, "I420 dimensions exceed 1280x720"};

    std::size_t total_bytes = 0;
    for (std::size_t index = 0; index < planes.size(); ++index) {
        const auto& plane = planes[index];
        const std::size_t columns = index == 0 ? width : width / 2;
        const std::size_t rows = index == 0 ? height : height / 2;
        if (plane.stride < columns || plane.stride > std::numeric_limits<std::size_t>::max() / rows ||
            plane.stride * rows != plane.size || plane.size > plane.allocated_bytes) {
            return Error{ErrorCode::invalid_frame, "I420 plane stride or byte count is invalid"};
        }
        if (plane.allocated_bytes > max_i420_bytes - total_bytes) {
            return Error{ErrorCode::unsupported_format, "I420 payload exceeds its byte budget"};
        }
        total_bytes += plane.allocated_bytes;
    }
    return ok();
}

}  // namespace media::detail
