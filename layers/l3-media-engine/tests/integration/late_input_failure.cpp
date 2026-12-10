#include "media/local_ports.hpp"
#include "media/session.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace {
using namespace media;
using namespace std::chrono_literals;

template <class T>
T require_value(Result<T> result) {
    if (auto* error = std::get_if<Error>(&result)) {
        throw std::runtime_error(error->detail);
    }
    return std::get<T>(std::move(result));
}

template <class F>
LaneSpec<F> make_lane(std::string id, LocalInput<F>& input, LocalOutput<F>& output) {
    return {std::move(id), "test", std::move(input.source), {}, std::move(output.sink)};
}

void test_late_failure_after_audio_eos() {
    auto audio_input = require_value(make_local_input<AudioFrame>());
    auto audio_output = require_value(make_local_output<AudioFrame>());
    auto video_input = require_value(make_local_input<VideoFrame>());
    auto video_output = require_value(make_local_output<VideoFrame>());
    audio_input.feeder->seal();

    SessionConfig config;
    config.audio = make_lane("audio", audio_input, audio_output);
    config.video = make_lane("video", video_input, video_output);
    auto session = require_value(Session::create(std::move(config)));
    require_value(session->start());

    const auto deadline = Clock::now() + 3s;
    if (!std::holds_alternative<EndOfStream>(audio_output.reader->read({{}, deadline}))) {
        throw std::runtime_error("audio did not reach EOS");
    }
    audio_input.feeder->fail({ErrorCode::adapter_failed, "late audio capture error"});

    VideoFrame frame;
    frame.width = 2;
    frame.height = 2;
    frame.meta.pts = 0us;
    frame.planes_i420 = {VideoPlane{2, {16, 32, 48, 64}}, VideoPlane{1, {128}}, VideoPlane{1, {128}}};
    require_value(video_input.feeder->submit(std::move(frame)));
    video_input.feeder->seal();

    auto video = video_output.reader->read({{}, deadline});
    const auto* received = std::get_if<VideoFrame>(&video);
    if (!received || received->planes_i420[0].bytes != std::vector<std::uint8_t>{16, 32, 48, 64}) {
        throw std::runtime_error("video did not continue after the late audio capture error");
    }
    if (!std::holds_alternative<EndOfStream>(video_output.reader->read({{}, deadline}))) {
        throw std::runtime_error("video did not reach EOS");
    }

    auto result = session->wait_until(deadline);
    const auto* report = std::get_if<std::shared_ptr<const SessionReport>>(&result);
    if (!report || (*report)->outcome != SessionOutcome::eos || (*report)->first_error) {
        throw std::runtime_error("late audio capture error replaced observed EOS");
    }
}
}  // namespace

int main() {
    try {
        test_late_failure_after_audio_eos();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
