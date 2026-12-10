#include "media/local_ports.hpp"

#include <gtest/gtest.h>
#include <string_view>
#include <utility>

namespace {
using namespace media;

TEST(media_error, explicit_and_default_status_both_mean_success) {
    static_assert(noexcept(ok()));
    EXPECT_TRUE(std::holds_alternative<std::monostate>(ok()));
    EXPECT_TRUE(std::holds_alternative<std::monostate>(Status{}));
}

TEST(media_error, diagnostic_names_cover_each_code_and_unknown_values) {
    constexpr std::pair<ErrorCode, std::string_view> names[] = {
        {ErrorCode::invalid_config, "invalid_config"},
        {ErrorCode::invalid_frame, "invalid_frame"},
        {ErrorCode::unsupported_format, "unsupported_format"},
        {ErrorCode::invalid_state, "invalid_state"},
        {ErrorCode::capacity_exceeded, "capacity_exceeded"},
        {ErrorCode::operation_aborted, "operation_aborted"},
        {ErrorCode::deadline_exceeded, "deadline_exceeded"},
        {ErrorCode::adapter_failed, "adapter_failed"},
        {ErrorCode::processor_failed, "processor_failed"},
        {ErrorCode::no_output, "no_output"},
    };
    static_assert(noexcept(error_code_name(ErrorCode::invalid_frame)));
    static_assert(error_code_name(static_cast<ErrorCode>(-1)) == "unknown");
    for (auto [code, name] : names) {
        EXPECT_EQ(error_code_name(code), name);
    }
}

TEST(media_error, port_preserves_validation_errors_and_distinguishes_frames_from_eof) {
    auto created = make_local_input<AudioFrame>();
    ASSERT_TRUE(std::holds_alternative<LocalInput<AudioFrame>>(created));
    auto& port = std::get<LocalInput<AudioFrame>>(created);

    const auto before_open = port.source->read({});
    const auto* state_error = std::get_if<Error>(&before_open);
    ASSERT_NE(state_error, nullptr);
    EXPECT_EQ(state_error->code, ErrorCode::invalid_state);
    ASSERT_TRUE(std::holds_alternative<std::monostate>(port.source->open({})));

    AudioFrame frame;
    const auto invalid = validate_frame(frame);
    const auto rejected = port.feeder->submit(std::move(frame));
    const auto* cause = std::get_if<Error>(&invalid);
    const auto* error = std::get_if<Error>(&rejected);
    ASSERT_NE(cause, nullptr);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, ErrorCode::invalid_frame);
    EXPECT_EQ(error->detail, cause->detail);
    EXPECT_FALSE(error->detail.empty());

    AudioFrame valid;
    valid.samples.push_back(42);
    ASSERT_TRUE(std::holds_alternative<std::monostate>(port.feeder->submit(std::move(valid))));
    port.feeder->seal();
    const auto received = port.source->read({});
    const auto* audio = std::get_if<AudioFrame>(&received);
    ASSERT_NE(audio, nullptr);
    ASSERT_EQ(audio->samples.size(), 1u);
    EXPECT_EQ(audio->samples.front(), 42);
    EXPECT_TRUE(std::holds_alternative<EndOfStream>(port.source->read({})));
}
}  // namespace
