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

using meili::transport::AlsaPlayback;

TEST(alsa_playback, preserves_pcm_across_irregular_writes_and_drain) {
    char pattern[] = "/tmp/meili-playback-XXXXXX";
    ASSERT_NE(::mkdtemp(pattern), nullptr);
    struct Recording {
        std::filesystem::path directory;
        ~Recording() {
            std::error_code ignored;
            std::filesystem::remove_all(directory, ignored);
        }
    } recording{pattern};
    const auto file = recording.directory / "actual.raw";
    std::vector<std::int16_t> expected(16385);
    for (std::size_t i = 0; i < expected.size(); ++i) {
        expected[i] = static_cast<std::int16_t>(static_cast<int>((i * 733u) % 65536u) - 32768);
    }
    expected[1] = 32767;
    const std::array<std::size_t, 6> chunks{1, 479, 481, 4097, 2, 37};
    AlsaPlayback output{"file:" + file.string() + ",raw"};
    output.write({});
    std::span<const std::int16_t> remaining{expected};
    for (std::size_t i = 0; !remaining.empty(); ++i) {
        const auto count = std::min(chunks[i % chunks.size()], remaining.size());
        output.write(remaining.first(count));
        remaining = remaining.subspan(count);
    }
    output.finish();
    output.finish();
    ASSERT_TRUE(std::filesystem::exists(file));
    ASSERT_EQ(std::filesystem::file_size(file), expected.size() * sizeof(expected.front()));
    std::ifstream input(file, std::ios::binary);
    std::vector<std::int16_t> actual(expected.size());
    ASSERT_TRUE(input.read(reinterpret_cast<char*>(actual.data()),
                           static_cast<std::streamsize>(actual.size() * sizeof(actual.front()))));
    EXPECT_EQ(actual, expected);
}

TEST(alsa_playback, rejects_writes_after_finishing_empty_stream) {
    AlsaPlayback output{"null"};
    output.finish();
    output.finish();
    const std::array<std::int16_t, 1> sample{42};
    EXPECT_THROW(output.write(sample), std::logic_error);
    EXPECT_THROW(output.write({}), std::logic_error);
}

TEST(alsa_playback, rejects_embedded_null_in_device_name) {
    const std::string device{"null\0typo", 9};
    EXPECT_THROW((AlsaPlayback{device}), std::invalid_argument);
}

TEST(alsa_playback, reports_unknown_device_at_open) {
    EXPECT_THROW((AlsaPlayback{"meili_absent_test_pcm"}), std::system_error);
}

}  // namespace
