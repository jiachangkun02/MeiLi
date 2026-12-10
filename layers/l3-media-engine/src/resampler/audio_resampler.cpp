#include "media/audio_resampler.hpp"

#include <soxr.h>

#include <array>
#include <stdexcept>

namespace media {

using Samples = std::vector<std::int16_t>;

struct AudioResampler::Impl {
    enum class State { processing, drained, failed };
    soxr_t handle;
    std::uint32_t input_rate;
    std::uint32_t output_rate;
    State state = State::processing;

    Impl(std::uint32_t in, std::uint32_t out) : input_rate(in), output_rate(out) {
        if (in < 8000 || in > 192000 || out < 8000 || out > 192000)
            throw std::invalid_argument("sample rates must be between 8000 and 192000 Hz");
        auto io = soxr_io_spec(SOXR_INT16_I, SOXR_INT16_I);
        io.flags |= SOXR_NO_DITHER;
        const auto quality = soxr_quality_spec(SOXR_MQ, 0);
        soxr_error_t error = nullptr;
        handle = soxr_create(in, out, 1, &error, &io, &quality, nullptr);
        if (!handle || error) {
            if (handle) soxr_delete(handle);
            throw std::runtime_error(soxr_strerror(error ? error : "cannot create resampler"));
        }
    }

    ~Impl() { soxr_delete(handle); }

    Result<Samples> process(std::span<const std::int16_t> input, bool drain) {
        // Allocate the full expected output before consuming input. soxr may
        // return delayed samples from earlier blocks in this call.
        const auto estimate = (std::uint64_t(input.size()) * output_rate + input_rate - 1) / input_rate;
        Samples output;
        output.reserve(static_cast<std::size_t>(estimate) + static_cast<std::size_t>(soxr_delay(handle)) + 2);
        std::array<std::int16_t, 2048> chunk;
        for (;;) {
            std::size_t used = 0, written = 0;
            const auto error = soxr_process(handle, drain ? nullptr : input.data(), input.size(),
                                            &used, chunk.data(), chunk.size(), &written);
            if (error || (!drain && !used && !written)) {
                state = State::failed;
                return Error{ErrorCode::processor_failed, error ? error : "resampler made no progress"};
            }
            output.insert(output.end(), chunk.begin(), chunk.begin() + written);
            input = input.subspan(used);
            if (drain ? written == 0 : input.empty()) break;
        }
        if (drain) state = State::drained;
        return output;
    }
};

AudioResampler::AudioResampler(std::uint32_t input_hz, std::uint32_t output_hz)
    : impl_(std::make_unique<Impl>(input_hz, output_hz)) {}
AudioResampler::~AudioResampler() = default;

Result<Samples> AudioResampler::push(std::span<const std::int16_t> samples) {
    if (impl_->state != Impl::State::processing)
        return Error{ErrorCode::invalid_state, "resampler is no longer accepting input"};
    if (samples.size() > impl_->input_rate)
        return Error{ErrorCode::capacity_exceeded, "push accepts at most one second of input"};
    if (samples.empty()) return Samples{};
    return impl_->process(samples, false);
}

Result<Samples> AudioResampler::flush() {
    if (impl_->state == Impl::State::drained) return Samples{};
    if (impl_->state == Impl::State::failed) return Error{ErrorCode::invalid_state, "resampler has failed"};
    return impl_->process({}, true);
}
} // namespace media
