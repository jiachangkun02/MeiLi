#include "media/local_ports.hpp"
#include "media/session.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace media;
using namespace std::chrono_literals;

template <typename T>
T require_value(Result<T> result) {
    if (auto* error = std::get_if<Error>(&result)) throw std::runtime_error(error->detail);
    return std::get<T>(std::move(result));
}

void test_blocked_sink_observes_input_failure() {
    auto input = require_value(make_local_input<AudioFrame>());
    auto output = require_value(make_local_output<AudioFrame>(LocalPortLimits{1, 1920, 20ms}));
    for (int i = 0; i < 2; ++i) {
        AudioFrame frame;
        frame.samples.resize(960, 12);
        require_value(input.feeder->submit(std::move(frame)));
    }

    SessionConfig config;
    config.audio.emplace();
    config.audio->stream_id = "pcm";
    config.audio->clock_id = "test";
    config.audio->source = std::move(input.source);
    config.audio->sink = std::move(output.sink);
    auto session = require_value(Session::create(std::move(config)));
    require_value(session->start());

    const auto deadline = Clock::now() + 3s;
    // No output consumer has run. The first write fills the only slot.
    for (;;) {
        const auto stats = session->stats().at(0);
        if (stats.frames_read == 2 && stats.writes_accepted == 1) break;
        if (Clock::now() >= deadline) throw std::runtime_error("did not reach backpressure");
        std::this_thread::yield();
    }
    input.feeder->fail({ErrorCode::adapter_failed, "local capture stopped"});
    const auto result = session->wait_until(deadline);
    const auto* report = std::get_if<std::shared_ptr<const SessionReport>>(&result);
    if (!report || (*report)->outcome != SessionOutcome::failed ||
        !(*report)->first_error || (*report)->first_error->detail != "local capture stopped" ||
        session->stats().at(0).writes_accepted != 1)
        throw std::runtime_error("wrong failure report or write accounting");

    const auto read = output.reader->read({{}, deadline});
    const auto* error = std::get_if<Error>(&read);
    if (!error || error->code != ErrorCode::operation_aborted)
        throw std::runtime_error("discard did not purge and interrupt the local reader");
}
}  // namespace

int main() {
    try {
        test_blocked_sink_observes_input_failure();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
