#include "media/speech_framer.hpp"

#include "media/frame.hpp"

#include <algorithm>
#include <new>
#include <utility>

namespace media {

SpeechFramer::SpeechFramer() : SpeechFramer(pcm_sample_rate_hz, 16'000, max_pcm_samples) {}

SpeechFramer::SpeechFramer(std::uint32_t input_rate_hz, std::uint32_t output_rate_hz,
                           std::size_t input_limit)
    : input_limit_(input_limit), resampler_(input_rate_hz, output_rate_hz), frame_size_(output_rate_hz / 50) {}

SpeechFramer SpeechFramer::for_playback(std::uint32_t input_rate_hz) {
    return SpeechFramer(input_rate_hz, pcm_sample_rate_hz, input_rate_hz);
}

SpeechFramer SpeechFramer::for_realtime_input() {
    return SpeechFramer(16'000, 24'000, 16'000);
}

Result<SpeechFramer::Frames> SpeechFramer::push(std::span<const std::int16_t> input) {
    if (state_ != State::open) {
        return Error{ErrorCode::invalid_state, "speech framer no longer accepts input"};
    }
    if (input.size() > input_limit_) {
        return Error{ErrorCode::capacity_exceeded, "speech framer input exceeds the per-call sample limit"};
    }
    return collect(input, false);
}

Result<SpeechFramer::Frames> SpeechFramer::flush() {
    if (state_ == State::drained) return Frames{};
    if (state_ == State::failed) {
        return Error{ErrorCode::invalid_state, "speech framer has failed"};
    }
    return collect({}, true);
}

Result<SpeechFramer::Frames> SpeechFramer::collect(
    std::span<const std::int16_t> input, bool final) {
    try {
        auto converted = final ? resampler_.flush() : resampler_.push(input);
        if (auto* error = std::get_if<Error>(&converted)) {
            state_ = State::failed;
            return std::move(*error);
        }
        auto samples = std::span<const std::int16_t>(std::get<std::vector<std::int16_t>>(converted));
        Frames frames;
        while (!samples.empty()) {
            pending_.reserve(frame_size_);
            const auto part = samples.first(std::min(samples.size(), frame_size_ - pending_.size()));
            pending_.insert(pending_.end(), part.begin(), part.end());
            samples = samples.subspan(part.size());
            if (pending_.size() == frame_size_) {
                frames.emplace_back().swap(pending_);
            }
        }
        if (final) {
            if (!pending_.empty()) {
                frames.push_back(pending_);
                pending_.clear();
            }
            state_ = State::drained;
        }
        return frames;
    } catch (const std::bad_alloc&) {
        // The resampler may already have consumed input. Retrying it would
        // silently duplicate or lose audio.
        state_ = State::failed;
        // An empty detail avoids another allocation while reporting OOM.
        return Error{ErrorCode::processor_failed, {}};
    }
}

} // namespace media
