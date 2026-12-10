#include "media/local_ports.hpp"
#include "media/session.hpp"

#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace media;
using namespace std::chrono_literals;
using folly::LogLevel;

struct RecordingHandler final : folly::LogHandler {
    void handleMessage(const folly::LogMessage& message, const folly::LogCategory*) override {
        if (observed_session) observed_state = observed_session->state();
        entries.emplace_back(message.getLevel(), message.getMessage());
    }
    void flush() override {}
    folly::LogHandlerConfig getConfig() const override { return {}; }

    // Each test has one session and reads its messages after the logging thread joins.
    std::vector<std::pair<LogLevel, std::string>> entries;
    Session* observed_session = nullptr;
    std::optional<SessionState> observed_state;
};

class SessionLogging : public ::testing::Test {
protected:
    void SetUp() override {
        category->replaceHandlers({handler});
        category->setLevel(LogLevel::INFO, false);
    }
    void TearDown() override {
        session.reset();
        category->replaceHandlers(std::move(previous_handlers));
        category->setLevel(previous_level.first, previous_level.second);
    }

    void create_session() {
        auto input = std::get<LocalInput<AudioFrame>>(make_local_input<AudioFrame>());
        auto output = std::get<LocalOutput<AudioFrame>>(make_local_output<AudioFrame>());
        SessionConfig config;
        config.audio.emplace();
        config.audio->stream_id = "test";
        config.audio->clock_id = "sample-clock";
        config.audio->source = std::move(input.source);
        config.audio->sink = std::move(output.sink);
        feeder = std::move(input.feeder);
        reader = std::move(output.reader);
        session = std::get<std::unique_ptr<Session>>(Session::create(std::move(config)));
    }

    void finish(SessionOutcome expected) {
        auto result = session->wait_until(Clock::now() + 5s);
        auto* report = std::get_if<std::shared_ptr<const SessionReport>>(&result);
        ASSERT_NE(report, nullptr);
        ASSERT_EQ((*report)->outcome, expected);
        session.reset();
    }

    folly::LogCategory* category = folly::LoggerDB::get().getCategory("meili.media.session");
    const std::pair<LogLevel, bool> previous_level = category->getLevelInfo();
    std::vector<std::shared_ptr<folly::LogHandler>> previous_handlers = category->getHandlers();
    std::shared_ptr<RecordingHandler> handler = std::make_shared<RecordingHandler>();
    std::unique_ptr<InputFeeder<AudioFrame>> feeder;
    std::unique_ptr<OutputReader<AudioFrame>> reader;
    std::unique_ptr<Session> session;
};

TEST_F(SessionLogging, natural_end_emits_one_info_record) {
    create_session();
    feeder->seal();
    ASSERT_TRUE(std::holds_alternative<std::monostate>(session->start()));
    ASSERT_NO_FATAL_FAILURE(finish(SessionOutcome::eos));
    ASSERT_EQ(handler->entries.size(), 1u);
    EXPECT_EQ(handler->entries.front().first, LogLevel::INFO);
    EXPECT_EQ(handler->entries.front().second, "session finished outcome=eos");
}

TEST_F(SessionLogging, errors_only_filters_success_and_records_the_first_failure_code) {
    category->setLevel(LogLevel::ERR, false);
    create_session();
    session->request_stop(StopMode::discard);
    ASSERT_NO_FATAL_FAILURE(finish(SessionOutcome::discarded));
    EXPECT_TRUE(handler->entries.empty());

    create_session();
    feeder->fail({ErrorCode::adapter_failed, "private adapter detail"});
    ASSERT_TRUE(std::holds_alternative<std::monostate>(session->start()));
    ASSERT_NO_FATAL_FAILURE(finish(SessionOutcome::failed));
    ASSERT_EQ(handler->entries.size(), 1u);
    EXPECT_EQ(handler->entries.front().first, LogLevel::ERR);
    EXPECT_EQ(handler->entries.front().second, "session finished outcome=failed error=adapter_failed");
}

TEST_F(SessionLogging, repeated_stop_before_start_emits_one_record) {
    create_session();
    // The host's log handler may query the session that produced the message.
    handler->observed_session = session.get();
    session->request_stop(StopMode::drain);
    session->request_stop(StopMode::discard);
    handler->observed_session = nullptr;
    ASSERT_NO_FATAL_FAILURE(finish(SessionOutcome::drained));
    EXPECT_EQ(handler->observed_state, SessionState::closed);
    ASSERT_EQ(handler->entries.size(), 1u);
    EXPECT_EQ(handler->entries.front().first, LogLevel::INFO);
    EXPECT_EQ(handler->entries.front().second, "session finished outcome=drained");
}
}  // namespace
