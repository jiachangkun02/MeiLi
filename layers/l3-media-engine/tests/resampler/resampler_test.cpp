#include "media/audio_resampler.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace {
using media::AudioResampler;
using Samples = std::vector<std::int16_t>;

Samples tone(std::size_t n, int rate, double hz) {
    Samples result(n);
    for (std::size_t i = 0; i < n; ++i) {
        result[i] = static_cast<std::int16_t>(16000 * std::sin(i * 2 * std::numbers::pi * hz / rate));
    }
    return result;
}

Samples convert(AudioResampler& stream, std::span<const std::int16_t> input, std::size_t chunk) {
    Samples output;
    while (!input.empty()) {
        auto part = input.first(std::min(input.size(), chunk));
        auto out = std::get<Samples>(stream.push(part));
        output.insert(output.end(), out.begin(), out.end());
        input = input.subspan(part.size());
    }
    auto tail = std::get<Samples>(stream.flush());
    output.insert(output.end(), tail.begin(), tail.end());
    return output;
}

TEST(resampler, uneven_chunks_preserve_duration_and_match_one_shot_after_flush) {
    const auto input = tone(44100, 44100, 440);
    AudioResampler chunked(44100, 8000), whole(44100, 8000);
    const auto pieces = convert(chunked, input, 127);
    const auto single = convert(whole, input, input.size());
    ASSERT_EQ(pieces.size(), 8000u);
    ASSERT_EQ(pieces.size(), single.size());
    int largest_difference = 0;
    for (std::size_t i = 0; i < pieces.size(); ++i)
        largest_difference = std::max(largest_difference, std::abs(int(pieces[i]) - single[i]));
    EXPECT_LE(largest_difference, 1);
    EXPECT_TRUE(std::get<Samples>(chunked.flush()).empty());
    EXPECT_EQ(std::get<media::Error>(chunked.push(input)).code, media::ErrorCode::invalid_state);
}

TEST(resampler, downsampling_preserves_voice_and_rejects_out_of_band_tone) {
    auto rms = [](const Samples& samples) {
        double sum = 0;
        const auto middle = std::span(samples).subspan(200, samples.size() - 400);
        for (const double value : middle) sum += value * value;
        return std::sqrt(sum / middle.size());
    };
    AudioResampler voice(48000, 16000), high(48000, 16000);
    const auto pass = convert(voice, tone(48000, 48000, 1000), 960);
    const auto stop = convert(high, tone(48000, 48000, 12000), 960);
    ASSERT_EQ(pass.size(), 16000u);
    ASSERT_EQ(stop.size(), pass.size());
    EXPECT_NEAR(rms(pass), 16000 / std::sqrt(2.), 100);
    EXPECT_LT(rms(stop), 20.);
}

TEST(resampler, emits_voice_during_a_live_stream_and_drains_the_remaining_samples) {
    AudioResampler stream(16000, 48000);
    const auto input = tone(8000, 16000, 500);
    Samples live;
    for (std::size_t offset = 0; offset < input.size(); offset += 320) {
        auto block = std::get<Samples>(stream.push(std::span(input).subspan(offset, 320)));
        live.insert(live.end(), block.begin(), block.end());
    }
    ASSERT_GE(live.size(), 960u);
    EXPECT_TRUE(std::any_of(live.begin(), live.end(), [](auto s) { return s > 8000; }));
    const auto tail = std::get<Samples>(stream.flush());
    EXPECT_EQ(live.size() + tail.size(), 24000u);
}

TEST(resampler, handles_empty_input_short_tail_and_recoverable_limit) {
    EXPECT_THROW(AudioResampler(0, 48000), std::invalid_argument);
    EXPECT_THROW(AudioResampler(48000, 200000), std::invalid_argument);
    AudioResampler up(8000, 48000);
    EXPECT_TRUE(std::get<Samples>(up.push({})).empty());
    EXPECT_EQ(std::get<media::Error>(up.push(Samples(8001))).code, media::ErrorCode::capacity_exceeded);
    const Samples original{100, -200, 300};
    EXPECT_EQ(convert(up, original, 1).size(), 18u);
    AudioResampler identity(48000, 48000);
    EXPECT_EQ(convert(identity, original, 1), original);
}
} // namespace
