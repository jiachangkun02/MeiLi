#include "transport/alsa_capture.hpp"
#include "transport/alsa_playback.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {
using meili::transport::AlsaCapture;
using meili::transport::AlsaPlayback;

TEST(alsa_capture, captures_file_samples_in_order_and_forwards_only_valid_samples_to_playback) {
    // This process owns its ALSA configuration and both virtual devices.
    ASSERT_EQ(::setenv("ALSA_CONFIG_PATH", MEILI_CAPTURE_TEST_CONFIG, 1), 0);
    char name[] = "/tmp/meili-capture-XXXXXX";
    ASSERT_NE(::mkdtemp(name), nullptr);
    struct Files {
        std::filesystem::path directory;
        ~Files() {
            std::error_code ignored;
            std::filesystem::remove_all(directory, ignored);
        }
    } files{name};
    const auto source = files.directory / "source.raw";
    const auto sink = files.directory / "sink.raw";
    std::vector<std::int16_t> expected(8193);
    for (std::size_t i = 0; i < expected.size(); ++i) {
        expected[i] = static_cast<std::int16_t>(static_cast<int>((i * 3307u) % 65536u) - 32768);
    }
    expected[1] = 32767;
    const auto nbytes = static_cast<std::streamsize>(expected.size() * sizeof(expected.front()));
    {
        std::ofstream fixture(source, std::ios::binary);
        ASSERT_TRUE(fixture.write(reinterpret_cast<const char*>(expected.data()), nbytes));
        fixture.close();
        ASSERT_TRUE(fixture);
    }

    AlsaCapture capture{"meili_input:" + source.string()};
    AlsaPlayback playback{"meili_output:" + sink.string()};
    const std::array<std::size_t, 6> requests{17, 1, 479, 480, 31, 481};
    std::array<std::int16_t, 481> buffer;
    constexpr std::int16_t untouched = 12345;
    std::size_t offset = 0;
    for (std::size_t turn = 0; offset < expected.size(); ++turn) {
        buffer.fill(untouched);
        const auto size = std::min(requests[turn % requests.size()], expected.size() - offset);
        ASSERT_EQ(capture.read({}), 0u);
        const auto count = capture.read(std::span{buffer}.first(size));
        ASSERT_GT(count, 0u);
        ASSERT_LE(count, size);
        ASSERT_TRUE(std::equal(buffer.begin(), buffer.begin() + count, expected.begin() + offset))
            << "PCM differs at or after sample " << offset;
        EXPECT_TRUE(std::all_of(buffer.begin() + count, buffer.end(),
                                [](auto sample) { return sample == untouched; }));
        playback.write(std::span{buffer}.first(count));
        offset += count;
    }
    capture.close();
    playback.finish();

    ASSERT_EQ(std::filesystem::file_size(sink), static_cast<std::uintmax_t>(nbytes));
    std::ifstream output(sink, std::ios::binary);
    std::vector<std::int16_t> replayed(expected.size());
    ASSERT_TRUE(output.read(reinterpret_cast<char*>(replayed.data()), nbytes));
    EXPECT_EQ(replayed, expected);
}

TEST(alsa_capture, clean_close_is_idempotent_and_rejects_even_empty_reads) {
    AlsaCapture capture{"null"};
    EXPECT_EQ(capture.read({}), 0u);
    capture.close();
    capture.close();
    std::array<std::int16_t, 1> sample{17};
    EXPECT_THROW((void)capture.read(sample), std::logic_error);
    EXPECT_EQ(sample.front(), 17);
    EXPECT_THROW((void)capture.read({}), std::logic_error);
}

TEST(alsa_capture, rejects_invalid_device_names_at_open) {
    EXPECT_THROW((AlsaCapture{std::string{"null\0ignored", 12}}), std::invalid_argument);
    EXPECT_THROW((AlsaCapture{"meili_absent_test_capture_device"}), std::system_error);
}
}  // namespace
