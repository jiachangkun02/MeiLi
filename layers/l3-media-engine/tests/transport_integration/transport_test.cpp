#include "media/error.hpp"

#if defined(MEILI_TEST_OPUS_WEBRTC) || defined(MEILI_TEST_PCMU_SIP)
#include "media/audio_codec.hpp"
#endif
#ifdef MEILI_TEST_OPUS_WEBRTC
#include "media/audio_resampler.hpp"
#endif
#ifdef MEILI_TEST_PCMU_SIP
#include "transport/sip.hpp"
#include "transport/sip_rtp.hpp"
#endif
#if defined(MEILI_TEST_OPUS_WEBRTC) || defined(MEILI_TEST_VP8_WEBRTC)
#include "transport/rtc.hpp"
#endif
#ifdef MEILI_TEST_VP8_WEBRTC
#include "media/video_codec.hpp"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
using namespace meili::transport;

template<class T>
T checked(media::Result<T> result) {
    if (const auto* err = std::get_if<media::Error>(&result))
        throw std::runtime_error(err->detail);
    return std::get<T>(std::move(result));
}

#if defined(MEILI_TEST_OPUS_WEBRTC) || defined(MEILI_TEST_PCMU_SIP)
std::vector<std::int16_t> make_tone(int rate, std::size_t count) {
    std::vector<std::int16_t> pcm(count);
    for (std::size_t i = 0; i < count; ++i) {
        const double angle = 2.0 * std::numbers::pi * 500.0 * i / rate;
        pcm[i] = static_cast<std::int16_t>(std::lround(6000.0 * std::sin(angle)));
    }
    return pcm;
}

// Compare energy at the original frequency, independently of codec latency/phase.
double tone_energy_fraction(std::span<const std::int16_t> pcm, int rate) {
    double sine = 0.0, cosine = 0.0, energy = 0.0;
    for (std::size_t i = 0; i < pcm.size(); ++i) {
        const double sample = pcm[i];
        const double phase = 2.0 * std::numbers::pi * 500.0 * i / rate;
        sine += sample * std::sin(phase);
        cosine += sample * std::cos(phase);
        energy += sample * sample;
    }
    return energy ? 2.0 * (sine * sine + cosine * cosine) / (pcm.size() * energy) : 0.0;
}
#endif

#if defined(MEILI_TEST_OPUS_WEBRTC) || defined(MEILI_TEST_VP8_WEBRTC)
constexpr std::uint32_t test_ssrc = 0x01020304;

// The public transport takes a full RTP packet. Use a fixed 12-byte RTP header
// so the decoder consumes only bytes recovered from the receiving peer.
std::vector<std::uint8_t> transfer_rtp(RtcPeer& sender, RtcPeer& receiver, RtcMedia media,
                                       std::uint16_t seq, std::uint32_t timestamp,
                                       std::span<const std::uint8_t> payload, bool marker) {
    const auto pt = sender.payload_type(media);
    RtcBytes packet{
        std::byte{0x80}, static_cast<std::byte>((marker ? 0x80 : 0) | pt),
        static_cast<std::byte>(seq >> 8), static_cast<std::byte>(seq),
        static_cast<std::byte>(timestamp >> 24), static_cast<std::byte>(timestamp >> 16),
        static_cast<std::byte>(timestamp >> 8), static_cast<std::byte>(timestamp),
        std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}
    };
    for (auto value : payload) packet.push_back(static_cast<std::byte>(value));
    sender.send_rtp(media, packet);
    auto received = receiver.receive_rtp(media, 3s);
    if (!received || *received != packet)
        throw std::runtime_error("SRTP changed the RTP header or payload, or ended before delivery");
    std::vector<std::uint8_t> result;
    result.reserve(received->size() - 12);
    for (std::size_t i = 12; i < received->size(); ++i)
        result.push_back(std::to_integer<std::uint8_t>((*received)[i]));
    return result;
}

void connect_track(RtcPeer& sender, RtcPeer& receiver, RtcMedia media) {
    sender.add_send_track(media, test_ssrc);
    const auto offer = sender.offer(5s);
    sender.apply_answer(receiver.answer(offer, 5s));
    receiver.wait_track(media, 5s);
    sender.wait_track(media, 5s);
}
#endif

#ifdef MEILI_TEST_OPUS_WEBRTC
TEST(transport_media, resampled_opus_crosses_srtp_and_decodes_to_original_tone) {
    RtcPeer sender("127.0.0.1"), receiver("127.0.0.1");
    connect_track(sender, receiver, RtcMedia::opus_audio);
    media::AudioResampler resampler(16000, 48000);
    auto encoder = checked(media::OpusEncoder::create());
    auto decoder = checked(media::OpusDecoder::create());
    constexpr int blocks = 50;
    constexpr int input_block = 320;  // 20 ms at 16 kHz
    constexpr int opus_frame = 960;   // 20 ms at 48 kHz
    const auto input = make_tone(16000, input_block * blocks);
    std::vector<std::int16_t> pending;
    std::vector<std::int16_t> output;
    int sent_frames = 0;
    for (int block = 0; block <= blocks; ++block) {
        auto samples = block == blocks ? checked(resampler.flush())
            : checked(resampler.push(std::span(input).subspan(block * input_block, input_block)));
        pending.insert(pending.end(), samples.begin(), samples.end());
        std::size_t consumed = 0;
        while (pending.size() - consumed >= opus_frame) {
            media::AudioFrame frame;
            frame.meta.sequence = sent_frames;
            frame.meta.pts = sent_frames * 20ms;
            frame.meta.duration = 20ms;
            const auto pcm = std::span(pending).subspan(consumed, opus_frame);
            frame.samples.assign(pcm.begin(), pcm.end());
            auto encoded = checked(encoder->encode(frame));
            auto wire = transfer_rtp(sender, receiver, RtcMedia::opus_audio, 100 + sent_frames,
                                     opus_frame * sent_frames, encoded.payload, sent_frames == 0);
            auto decoded = checked(decoder->decode(wire));
            ASSERT_EQ(decoded.sample_rate_hz, 48000u);
            ASSERT_EQ(decoded.samples.size(), static_cast<std::size_t>(opus_frame));
            output.insert(output.end(), decoded.samples.begin(), decoded.samples.end());
            consumed += opus_frame;
            ++sent_frames;
        }
        pending.erase(pending.begin(), pending.begin() + consumed);
        if (block + 1 == blocks / 2) {
            // The call is still live. Allow filter lookahead, then require decoded speech.
            ASSERT_GT(output.size(), static_cast<std::size_t>(opus_frame));
            EXPECT_GT(tone_energy_fraction(std::span(output).subspan(opus_frame), 48000), 0.9);
        }
    }
    EXPECT_TRUE(pending.empty());
    EXPECT_EQ(sent_frames, blocks);
    ASSERT_EQ(output.size(), input.size() * 3);
    // Skip one frame of startup delay before projecting onto the 500 Hz tone.
    EXPECT_GT(tone_energy_fraction(std::span(output).subspan(960), 48000), 0.9);
}
#endif

#ifdef MEILI_TEST_PCMU_SIP
TEST(transport_media, sip_negotiates_pcmu_ports_and_delivers_decodable_voice) {
    SipEndpoint caller("127.0.0.1"), callee("127.0.0.1");
    PcmuRtpPort caller_audio("127.0.0.1"), callee_audio("127.0.0.1");
    const auto call = caller.invite(callee.uri(), caller_audio.offer());
    const auto incoming = callee.wait_event(3s);
    ASSERT_TRUE(incoming);
    ASSERT_EQ(incoming->type, SipEventType::incoming);
    callee.answer(incoming->call, callee_audio.answer(incoming->sdp));
    const auto established = caller.wait_event(3s);
    ASSERT_TRUE(established);
    ASSERT_EQ(established->type, SipEventType::established);
    ASSERT_EQ(established->call, call);
    caller_audio.apply_answer(established->sdp);
    const auto ack = callee.wait_event(3s);
    ASSERT_TRUE(ack);
    ASSERT_EQ(ack->type, SipEventType::established);

    auto pcm = make_tone(8000, 160);
    auto encoded = checked(media::encode_pcmu(pcm));
    caller_audio.send(encoded, true);
    auto received = callee_audio.receive(3s);
    ASSERT_TRUE(received);
    EXPECT_TRUE(received->marker);
    EXPECT_EQ(received->pcmu, encoded);
    auto decoded = checked(media::decode_pcmu(received->pcmu));
    ASSERT_EQ(decoded.size(), pcm.size());
    EXPECT_GT(tone_energy_fraction(decoded, 8000), 0.99);
    caller.hangup(call);
    for (auto* end : {&caller, &callee}) {
        const auto event = end->wait_event(3s);
        ASSERT_TRUE(event);
        EXPECT_EQ(event->type, SipEventType::ended);
    }
}
#endif

#ifdef MEILI_TEST_VP8_WEBRTC
TEST(transport_media, small_vp8_keyframe_crosses_srtp_and_preserves_luma_pattern) {
    RtcPeer sender("127.0.0.1"), receiver("127.0.0.1");
    connect_track(sender, receiver, RtcMedia::vp8_video);
    media::VideoFrame frame;
    frame.width = 64;
    frame.height = 32;
    frame.meta.pts = 0us;
    for (std::size_t i = 0; i < frame.planes_i420.size(); ++i) {
        auto& plane = frame.planes_i420[i];
        plane.stride = i == 0 ? frame.width : frame.width / 2;
        constexpr std::uint8_t fill[] = {0, 80, 180};
        plane.bytes.resize(plane.stride * (i == 0 ? frame.height : frame.height / 2), fill[i]);
    }
    auto& y = frame.planes_i420[0];
    for (std::size_t i = 0; i < y.bytes.size(); ++i)
        y.bytes[i] = (i % y.stride < frame.width / 2) ? 32 : 220;
    media::Vp8Encoder encoder;
    auto encoded = checked(encoder.encode(frame, true));
    ASSERT_TRUE(encoded.keyframe);
    // A tiny frame fits one datagram. RFC 7741 S=1/partition 0 prefixes this
    // payload; encoding and RTP fragmentation are separate operations.
    ASSERT_LE(encoded.bytes.size() + 13, 1200u);
    std::vector<std::uint8_t> payload{0x10};
    payload.insert(payload.end(), encoded.bytes.begin(), encoded.bytes.end());
    auto wire = transfer_rtp(sender, receiver, RtcMedia::vp8_video, 19, 9000, payload, true);
    ASSERT_GT(wire.size(), 1u);
    ASSERT_EQ(wire.front(), 0x10);
    media::Vp8Decoder decoder;
    auto displayed = checked(decoder.decode_next(std::span(wire).subspan(1)));
    ASSERT_TRUE(displayed);
    const auto& decoded = *displayed;
    ASSERT_EQ(decoded.width, frame.width);
    ASSERT_EQ(decoded.height, frame.height);
    const auto& luma = decoded.planes_i420[0];
    for (unsigned row = 0; row < frame.height; ++row) {
        for (unsigned col = 0; col < frame.width; ++col)
            ASSERT_NEAR(luma.bytes[row * luma.stride + col], y.bytes[row * y.stride + col], 8);
    }
    for (std::size_t p = 1; p <= 2; ++p) {
        const auto& chroma = decoded.planes_i420[p];
        for (unsigned row = 0; row < frame.height / 2; ++row)
            for (unsigned col = 0; col < frame.width / 2; ++col)
                ASSERT_NEAR(chroma.bytes[row * chroma.stride + col], frame.planes_i420[p].bytes.front(), 8);
    }
}
#endif

}  // namespace
