#pragma once

#include "media/error.hpp"

#include <cstddef>
#include <cstdint>

namespace media {

// A value snapshot of one queue. Accepted frames are queued, read, evicted or purged.
struct QueueStats {
    std::size_t queued_frames = 0;
    std::size_t queued_bytes = 0;      // Allocated payload storage, including plane padding.
    Microseconds queued_audio_time{};  // Duration of queued PCM samples. Zero for video.
    Microseconds oldest_age{};         // Time since the oldest enqueue. Zero when empty.
    std::uint64_t accepted = 0;
    std::uint64_t read = 0;
    std::uint64_t evicted = 0;         // Removed to admit a newer frame.
    std::uint64_t rejected = 0;        // Enqueue attempts rejected by this queue.
    std::uint64_t purged = 0;          // Discarded on abort or failure.
};

}  // namespace media
