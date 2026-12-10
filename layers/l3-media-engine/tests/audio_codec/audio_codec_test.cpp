#include "media/audio_codec.hpp"

#include <gtest/gtest.h>
#include <opus/opus.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <numbers>

namespace {
using namespace media;
using media::OpusDecoder;
using media::OpusEncoder;

TEST(audio_codec, standard_opus_silence_yields_a_20ms_mono_frame) {
    auto decoder = std::get<0>(OpusDecoder::create());
    const std::array<std::uint8_t, 3> silence{0xfc, 0xff, 0xfe};
    FrameMeta meta{3, Microseconds(60'000), Microseconds(20'000), 2};
    auto frame = std::get<0>(decoder->decode(silence, meta));
    EXPECT_EQ(frame.sample_rate_hz, 48000u);
    EXPECT_EQ(frame.channels, 1u);
    EXPECT_EQ(frame.samples, std::vector<std::int16_t>(960, 0));
    EXPECT_EQ(frame.meta.pts, meta.pts);
    EXPECT_EQ(frame.meta.dropped_before, 2u);
}

TEST(audio_codec, opus_preserves_tone_and_metadata_across_packets_and_a_loss) {
    auto encoder = std::get<0>(OpusEncoder::create());
    auto decoder = std::get<0>(OpusDecoder::create());
    int status = OPUS_OK;
    std::unique_ptr<::OpusDecoder, decltype(&opus_decoder_destroy)> reference(
        opus_decoder_create(48000, 1, &status), &opus_decoder_destroy);
    ASSERT_EQ(status, OPUS_OK);
    ASSERT_NE(reference.get(), nullptr);
    for (unsigned n = 0; n < 8; ++n) {
        SCOPED_TRACE(n);
        AudioFrame in;
        in.meta = {n, Microseconds(n * 20'000), Microseconds(20'000), 0};
        for (int i = 0; i < 960; ++i) {
            const double phase = 2 * std::numbers::pi * 500 * (n * 960 + i) / 48000;
            in.samples.push_back(static_cast<std::int16_t>(12000 * std::sin(phase)));
        }
        auto packet = std::get<0>(encoder->encode(in));
        ASSERT_FALSE(packet.payload.empty());
        EXPECT_LE(packet.payload.size(), 1275u);
        EXPECT_EQ(packet.meta.sequence, n);
        EXPECT_EQ(packet.meta.pts, in.meta.pts);
        const bool lost = n == 3;
        auto out = std::get<0>(lost ? decoder->conceal(960, in.meta)
                                      : decoder->decode(packet.payload, packet.meta));
        ASSERT_EQ(out.samples.size(), 960u);
        EXPECT_EQ(out.meta.pts, in.meta.pts);
        std::vector<std::int16_t> expected(960);
        const int count = opus_decode(reference.get(), lost ? nullptr : packet.payload.data(),
                                      lost ? 0 : static_cast<opus_int32>(packet.payload.size()),
                                      expected.data(), 960, 0);
        ASSERT_EQ(count, 960);
        if (lost) {
            ASSERT_TRUE(std::any_of(expected.begin(), expected.end(), [](auto s) { return s != 0; }));
        }
        EXPECT_EQ(out.samples, expected);
        if (n == 7) {
            // Unknown codec lookahead changes the phase. Check energy at the source frequency.
            double sine = 0, cosine = 0;
            for (int i = 0; i < 960; ++i) {
                const double phase = 2 * std::numbers::pi * 500 * i / 48000;
                sine += out.samples[i] * std::sin(phase);
                cosine += out.samples[i] * std::cos(phase);
            }
            EXPECT_GT(2 * std::hypot(sine, cosine) / 960, 6000);
        }
    }
}

TEST(audio_codec, opus_validates_format_packet_and_time_before_consumption) {
    EXPECT_TRUE(std::holds_alternative<Error>(OpusEncoder::create(0)));
    auto encoder = std::get<0>(OpusEncoder::create());
    auto decoder = std::get<0>(OpusDecoder::create());
    AudioFrame pcm;
    pcm.samples.resize(300);
    EXPECT_TRUE(std::holds_alternative<Error>(encoder->encode(pcm)));
    pcm.samples.resize(960);
    pcm.channels = 2;
    EXPECT_TRUE(std::holds_alternative<Error>(encoder->encode(pcm)));
    const std::array<std::uint8_t, 1> malformed{0xff};
    EXPECT_TRUE(std::holds_alternative<Error>(decoder->decode({})));
    EXPECT_TRUE(std::holds_alternative<Error>(decoder->decode(malformed)));
    EXPECT_TRUE(std::holds_alternative<Error>(decoder->decode(std::vector<std::uint8_t>(1276))));
    EXPECT_TRUE(std::holds_alternative<Error>(decoder->conceal(959)));
    for (std::size_t length : {120u, 240u, 480u, 960u}) {
        pcm.channels = 1;
        pcm.samples.resize(length);
        auto packet = std::get<0>(encoder->encode(pcm));
        FrameMeta wrong;
        wrong.duration = Microseconds(1);
        EXPECT_TRUE(std::holds_alternative<Error>(decoder->decode(packet.payload, wrong)));
        EXPECT_EQ(std::get<0>(decoder->decode(packet.payload)).samples.size(), length);
    }
}

TEST(audio_codec, pcmu_matches_wire_codes_including_full_scale_and_silence) {
    const std::vector<std::int16_t> input{0, 1000, -1000, 32767, -32768, -1};
    const std::vector<std::uint8_t> expected{0xff, 0xce, 0x4e, 0x80, 0x00, 0x7e};
    EXPECT_EQ(std::get<0>(encode_pcmu(input)), expected);
    EXPECT_EQ(std::get<0>(decode_pcmu(expected)),
              (std::vector<std::int16_t>{0, 988, -988, 32124, -32124, -8}));
    EXPECT_EQ(std::get<0>(encode_pcmu(std::vector<std::int16_t>(160))),
              std::vector<std::uint8_t>(160, 0xff));
    EXPECT_EQ(std::get<0>(decode_pcmu(std::array<std::uint8_t, 2>{0xff, 0x7f})),
              (std::vector<std::int16_t>{0, 0}));
    EXPECT_TRUE(std::holds_alternative<Error>(encode_pcmu({})));
    EXPECT_TRUE(std::holds_alternative<Error>(decode_pcmu(std::vector<std::uint8_t>(1601))));
}
} // namespace
