#include "media/audio_codec.hpp"

#include <opus/opus.h>
extern "C" {
#include <rem/rem_g711.h>
}

#include <algorithm>
#include <limits>
#include <utility>

namespace media {
namespace {
constexpr std::size_t max_opus_packet = 1275;
constexpr std::size_t max_pcmu_packet = 1600; // 200 ms at the RTP/AVP PCMU clock.

Error opus_error(int code) {
    return {code == OPUS_INVALID_PACKET ? ErrorCode::invalid_frame : ErrorCode::processor_failed,
            opus_strerror(code)};
}

// Validate decoded timing before mutating a stateful decoder.
Result<AudioFrame> prepare_frame(std::size_t samples, FrameMeta meta) {
    AudioFrame frame;
    frame.meta = meta;
    frame.samples.resize(samples);
    auto status = validate_frame(frame);
    if (auto* error = std::get_if<Error>(&status)) return std::move(*error);
    return frame;
}
} // namespace

struct OpusEncoder::Impl {
    ::OpusEncoder* native = nullptr;
    ~Impl() { if (native) opus_encoder_destroy(native); }
};

OpusEncoder::OpusEncoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
OpusEncoder::~OpusEncoder() = default;

Result<std::unique_ptr<OpusEncoder>> OpusEncoder::create(int bitrate_bps) {
    if (bitrate_bps < 500 || bitrate_bps > 512000)
        return Error{ErrorCode::invalid_config, "Opus bitrate must be 500..512000 bps"};
    auto impl = std::make_unique<Impl>();
    int status = OPUS_OK;
    impl->native = opus_encoder_create(pcm_sample_rate_hz, 1, OPUS_APPLICATION_VOIP, &status);
    if (status != OPUS_OK) return opus_error(status);
    status = opus_encoder_ctl(impl->native, OPUS_SET_BITRATE(bitrate_bps));
    if (status != OPUS_OK) return opus_error(status);
    return std::unique_ptr<OpusEncoder>(new OpusEncoder(std::move(impl)));
}

Result<OpusPacket> OpusEncoder::encode(const AudioFrame& pcm) {
    auto status = validate_frame(pcm);
    if (auto* error = std::get_if<Error>(&status)) return std::move(*error);
    const auto length = pcm.samples.size();
    if (length != 120 && length != 240 && length != 480 && length != 960)
        return Error{ErrorCode::unsupported_format, "Opus requires 120, 240, 480 or 960 PCM samples"};
    OpusPacket packet{pcm.meta, std::vector<std::uint8_t>(max_opus_packet)};
    const auto count = opus_encode(impl_->native, pcm.samples.data(), static_cast<int>(length),
                                   packet.payload.data(), static_cast<opus_int32>(packet.payload.size()));
    if (count < 0) return opus_error(count);
    packet.payload.resize(static_cast<std::size_t>(count));
    return packet;
}

struct OpusDecoder::Impl {
    ::OpusDecoder* native = nullptr;
    ~Impl() { if (native) opus_decoder_destroy(native); }

    Result<AudioFrame> read(std::span<const std::uint8_t> packet, std::size_t length, FrameMeta meta) {
        auto result = prepare_frame(length, meta);
        auto* frame = std::get_if<AudioFrame>(&result);
        if (!frame) return result;
        const auto count = opus_decode(native, packet.empty() ? nullptr : packet.data(),
                                       static_cast<opus_int32>(packet.size()), frame->samples.data(),
                                       static_cast<int>(length), 0);
        if (count < 0) return opus_error(count);
        if (static_cast<std::size_t>(count) != length)
            return Error{ErrorCode::processor_failed, "unexpected Opus decoded sample count"};
        return result;
    }
};

OpusDecoder::OpusDecoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
OpusDecoder::~OpusDecoder() = default;

Result<std::unique_ptr<OpusDecoder>> OpusDecoder::create() {
    auto impl = std::make_unique<Impl>();
    int status = OPUS_OK;
    impl->native = opus_decoder_create(pcm_sample_rate_hz, 1, &status);
    if (status != OPUS_OK) return opus_error(status);
    return std::unique_ptr<OpusDecoder>(new OpusDecoder(std::move(impl)));
}

Result<AudioFrame> OpusDecoder::decode(std::span<const std::uint8_t> payload, FrameMeta meta) {
    if (payload.empty() || payload.size() > max_opus_packet)
        return Error{ErrorCode::invalid_frame, "Opus payload requires 1..1275 bytes"};
    const auto length = opus_packet_get_nb_samples(payload.data(), static_cast<opus_int32>(payload.size()),
                                                   pcm_sample_rate_hz);
    if (length <= 0) return Error{ErrorCode::invalid_frame, "invalid Opus packet duration"};
    if (static_cast<std::size_t>(length) > max_pcm_samples)
        return Error{ErrorCode::unsupported_format, "Opus packet exceeds 20 ms"};
    return impl_->read(payload, static_cast<std::size_t>(length), meta);
}

Result<AudioFrame> OpusDecoder::conceal(std::size_t missing_samples, FrameMeta meta) {
    if (!missing_samples || missing_samples > max_pcm_samples || missing_samples % 120 != 0)
        return Error{ErrorCode::invalid_frame, "concealment requires 2.5 ms steps up to 20 ms"};
    return impl_->read({}, missing_samples, meta);
}

Result<std::vector<std::uint8_t>> encode_pcmu(std::span<const std::int16_t> pcm_8khz) {
    if (pcm_8khz.empty() || pcm_8khz.size() > max_pcmu_packet)
        return Error{ErrorCode::invalid_frame, "PCMU block requires 1..1600 mono 8 kHz samples"};
    std::vector<std::uint8_t> wire(pcm_8khz.size());
    std::transform(pcm_8khz.begin(), pcm_8khz.end(), wire.begin(), [](std::int16_t sample) {
        // G.711 uses a 14-bit linear input. Round signed PCM down to that grid
        // before librem takes the magnitude, especially for -1, -2 and -3.
        const int quantized = (static_cast<int>(sample) >> 2) * 4;
        // librem negates int16_t internally. -32767 shares the full-scale code.
        const int bottom = -std::numeric_limits<std::int16_t>::max();
        return g711_pcm2ulaw(static_cast<std::int16_t>(std::max(quantized, bottom)));
    });
    return wire;
}

Result<std::vector<std::int16_t>> decode_pcmu(std::span<const std::uint8_t> payload) {
    if (payload.empty() || payload.size() > max_pcmu_packet)
        return Error{ErrorCode::invalid_frame, "PCMU payload requires 1..1600 bytes"};
    std::vector<std::int16_t> samples(payload.size());
    std::transform(payload.begin(), payload.end(), samples.begin(), [](std::uint8_t code) -> std::int16_t {
        // librem represents the two mu-law zero codes as +/-2.
        return (code & 0x7f) == 0x7f ? 0 : g711_ulaw2pcm(code);
    });
    return samples;
}
} // namespace media
