#include "media/speech_framer.hpp"

#include "media/audio_resampler.hpp"
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
using Samples = std::vector<std::int16_t>;
using Frames = std::vector<Samples>;

Samples chirp(std::size_t count) {
    Samples signal(count);
    for (std::size_t i = 0; i < signal.size(); ++i) {
        const double t = static_cast<double>(i) / 48000;
        signal[i] = static_cast<std::int16_t>(
            12000 * std::sin(2 * std::numbers::pi * (300 * t + 500 * t * t)));
    }
    return signal;
}

TEST(SpeechFramer, IrregularInputStreamsWholeFramesAndMatchesContinuousConversion) {
    // 48000 input samples produce 16000 output samples, plus a 123-sample tail.
    const auto signal = chirp(48000 + 369);
    const auto input = std::span<const std::int16_t>(signal);
    media::AudioResampler reference(48000, 16000);
    Samples expected;
    for (const auto chunk : {input.first(48000), input.last(369)}) {
        auto converted = reference.push(chunk);
        ASSERT_TRUE(std::holds_alternative<Samples>(converted));
        const auto& samples = std::get<Samples>(converted);
        expected.insert(expected.end(), samples.begin(), samples.end());
    }
    auto drained = reference.flush();
    ASSERT_TRUE(std::holds_alternative<Samples>(drained));
    const auto& end = std::get<Samples>(drained);
    expected.insert(expected.end(), end.begin(), end.end());
    ASSERT_EQ(expected.size(), 16123u);
    ASSERT_GT(*std::max_element(expected.begin(), expected.end()), 10000);

    media::SpeechFramer framer;
    const std::array<std::size_t, 6> sizes{1, 959, 127, 960, 80, 317};
    Samples actual;
    Samples capture_buffer(960);
    for (std::size_t offset = 0, round = 0; offset < input.size(); ++round) {
        const auto count = std::min(sizes[round % sizes.size()], input.size() - offset);
        std::copy_n(input.begin() + offset, count, capture_buffer.begin());
        auto output = framer.push(std::span(capture_buffer).first(count));
        std::fill(capture_buffer.begin(), capture_buffer.end(), -32000);
        ASSERT_TRUE(std::holds_alternative<Frames>(output));
        for (const auto& frame : std::get<Frames>(output)) {
            ASSERT_EQ(frame.size(), 320u);
            actual.insert(actual.end(), frame.begin(), frame.end());
        }
        offset += count;
        if (offset >= 24000) {
            ASSERT_FALSE(actual.empty());
        }
    }
    auto final = framer.flush();
    ASSERT_TRUE(std::holds_alternative<Frames>(final));
    const auto& frames = std::get<Frames>(final);
    ASSERT_FALSE(frames.empty());
    for (std::size_t i = 0; i < frames.size(); ++i) {
        ASSERT_EQ(frames[i].size(), i + 1 == frames.size() ? 123u : 320u);
        actual.insert(actual.end(), frames[i].begin(), frames[i].end());
    }
    EXPECT_EQ(actual, expected);
}

TEST(SpeechFramer, OversizedInputIsRecoverableAndDoesNotAlterThePendingAudio) {
    const auto signal = chirp(960);
    const auto input = std::span<const std::int16_t>(signal);
    media::SpeechFramer clean;
    media::SpeechFramer framer;
    Frames expected, actual;
    auto append = [](media::Result<Frames> result, Frames& output) {
        ASSERT_TRUE(std::holds_alternative<Frames>(result));
        const auto& frames = std::get<Frames>(result);
        output.insert(output.end(), frames.begin(), frames.end());
    };
    append(clean.push(input), expected);
    append(clean.flush(), expected);
    ASSERT_EQ(expected.size(), 1u);
    ASSERT_EQ(expected.front().size(), 320u);
    append(framer.push(input.first(480)), actual);
    auto rejected = framer.push(Samples(961, 32000));
    ASSERT_TRUE(std::holds_alternative<media::Error>(rejected));
    EXPECT_EQ(std::get<media::Error>(rejected).code, media::ErrorCode::capacity_exceeded);
    auto idle = framer.push({});
    ASSERT_TRUE(std::holds_alternative<Frames>(idle));
    EXPECT_TRUE(std::get<Frames>(idle).empty());
    append(framer.push(input.last(480)), actual);
    append(framer.flush(), actual);
    EXPECT_EQ(actual, expected);
}

TEST(SpeechFramer, EmptyStreamFlushIsIdempotentAndRejectsEveryLaterPush) {
    media::SpeechFramer framer;
    for (int round = 0; round < 2; ++round) {
        auto output = framer.flush();
        ASSERT_TRUE(std::holds_alternative<Frames>(output));
        EXPECT_TRUE(std::get<Frames>(output).empty());
    }
    for (const auto count : {0, 1, 960, 961}) {
        auto rejected = framer.push(Samples(count));
        ASSERT_TRUE(std::holds_alternative<media::Error>(rejected));
        EXPECT_EQ(std::get<media::Error>(rejected).code, media::ErrorCode::invalid_state);
    }
}

TEST(SpeechFramer, ShortStreamFlushEmitsOnlyItsRealSamplesOnce) {
    media::SpeechFramer framer;
    auto started = framer.push(chirp(3));
    ASSERT_TRUE(std::holds_alternative<Frames>(started));
    EXPECT_TRUE(std::get<Frames>(started).empty());
    auto tail = framer.flush();
    ASSERT_TRUE(std::holds_alternative<Frames>(tail));
    ASSERT_EQ(std::get<Frames>(tail).size(), 1u);
    EXPECT_EQ(std::get<Frames>(tail).front().size(), 1u);
    auto done = framer.flush();
    ASSERT_TRUE(std::holds_alternative<Frames>(done));
    EXPECT_TRUE(std::get<Frames>(done).empty());
}

TEST(SpeechFramer, PlaybackAt48kHzPreservesEverySampleAcrossFrameBoundaries) {
    auto expected = chirp(2 * 960 + 13);
    expected[959] = std::numeric_limits<std::int16_t>::min();
    expected[960] = std::numeric_limits<std::int16_t>::max();
    auto playback = media::SpeechFramer::for_playback(48000);
    Samples source = expected;
    auto input = std::span(source);
    Samples actual;
    for (const auto count : {1u, 960u, 959u, 13u}) {
        auto result = playback.push(input.first(count));
        ASSERT_TRUE(std::holds_alternative<Frames>(result));
        std::fill_n(input.begin(), count, -12345);
        for (const auto& frame : std::get<Frames>(result)) {
            ASSERT_EQ(frame.size(), 960u);
            actual.insert(actual.end(), frame.begin(), frame.end());
        }
        input = input.subspan(count);
    }
    EXPECT_EQ(actual.size(), 1920u);
    auto tail = playback.flush();
    ASSERT_TRUE(std::holds_alternative<Frames>(tail));
    const auto& frames = std::get<Frames>(tail);
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_EQ(frames.front().size(), 13u);
    actual.insert(actual.end(), frames.front().begin(), frames.front().end());
    EXPECT_EQ(actual, expected);
}

TEST(SpeechFramer, PlaybackConvertsOneSecondAtTheSourceRateAndDrainsItsRealTail) {
    for (const std::size_t rate : {8000u, 22050u, 24000u, 192000u}) {
        SCOPED_TRACE(rate);
        auto framer = media::SpeechFramer::for_playback(rate);
        Samples input(rate + rate / 100);
        const auto tone = [](std::size_t i, std::size_t hz) {
            return 12000 * std::sin(2 * std::numbers::pi * 400 * i / hz);
        };
        for (std::size_t i = 0; i < input.size(); ++i) {
            input[i] = static_cast<std::int16_t>(tone(i, rate));
        }

        const auto over_limit = framer.push(std::span(input).first(rate + 1));
        ASSERT_TRUE(std::holds_alternative<media::Error>(over_limit));
        ASSERT_EQ(std::get<media::Error>(over_limit).code, media::ErrorCode::capacity_exceeded);

        Samples actual;
        auto stream = std::span<const std::int16_t>(input);
        for (const auto chunk : {stream.first(rate), stream.subspan(rate)}) {
            auto converted = framer.push(chunk);
            ASSERT_TRUE(std::holds_alternative<Frames>(converted));
            for (const auto& frame : std::get<Frames>(converted)) {
                ASSERT_EQ(frame.size(), 960u);
                actual.insert(actual.end(), frame.begin(), frame.end());
            }
        }
        ASSERT_FALSE(actual.empty());
        auto drained = framer.flush();
        ASSERT_TRUE(std::holds_alternative<Frames>(drained));
        const auto& frames = std::get<Frames>(drained);
        ASSERT_FALSE(frames.empty());
        const auto count = static_cast<std::size_t>(std::lround(48000.0 * input.size() / rate));
        for (std::size_t i = 0; i < frames.size(); ++i) {
            ASSERT_EQ(frames[i].size(), i + 1 == frames.size() ? count % 960 : 960u);
            actual.insert(actual.end(), frames[i].begin(), frames[i].end());
        }
        ASSERT_EQ(actual.size(), count);
        // Verify the input tone on the output clock, allowing filter edges to settle.
        double peak_error = 0;
        for (std::size_t i = 480; i + 480 < actual.size(); ++i) {
            peak_error = std::max(peak_error, std::abs(actual[i] - tone(i, 48000)));
        }
        EXPECT_LT(peak_error, 10.0);
    }
}

TEST(SpeechFramer, PlaybackRejectsRatesOutsideTheConverterRangeAtConstruction) {
    for (const auto rate : {0u, 7999u, 192001u}) {
        EXPECT_THROW((void)media::SpeechFramer::for_playback(rate), std::invalid_argument);
    }
}
} // namespace
