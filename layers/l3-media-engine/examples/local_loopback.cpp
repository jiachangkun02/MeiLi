// Generate one second of local media, run both lanes, then consume the results.
#include "media/local_ports.hpp"
#include "media/sample_processors.hpp"
#include "media/session.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace media;
using namespace std::chrono_literals;

constexpr int audio_blocks = 50;
constexpr int video_frames = 30;
constexpr int samples_per_block = 960;
constexpr int width = 64;
constexpr int height = 36;

std::runtime_error media_failure(const Error& error) {
    return std::runtime_error(std::string(error_code_name(error.code)) + ": " + error.detail);
}

template <typename T>
T unwrap(Result<T> result) {
    if (const auto* error = std::get_if<Error>(&result))
        throw media_failure(*error);
    return std::get<T>(std::move(result));
}

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

FrameMeta frame_time(int index, int rate) {
    const auto pts = Microseconds(index * 1000000 / rate);
    const auto end = Microseconds((index + 1) * 1000000 / rate);
    return {static_cast<std::uint64_t>(index), pts, end - pts, 0};
}

std::int16_t sample_at(int frame, int offset) {
    return static_cast<std::int16_t>(((frame * samples_per_block + offset) % 513) - 256);
}

std::uint8_t pixel_at(int frame, int plane, std::size_t offset) {
    return static_cast<std::uint8_t>((17 * frame + 73 * plane + offset) % 256);
}

AudioFrame make_pcm(int index) {
    AudioFrame frame;
    frame.meta = frame_time(index, audio_blocks);
    frame.samples.resize(samples_per_block);
    for (int i = 0; i < samples_per_block; ++i)
        frame.samples[i] = sample_at(index, i);
    return frame;
}

VideoFrame make_i420(int index) {
    VideoFrame frame;
    frame.meta = frame_time(index, video_frames);
    frame.width = width;
    frame.height = height;
    for (int p = 0; p < 3; ++p) {
        auto& plane = frame.planes_i420[p];
        plane.stride = p == 0 ? width : width / 2;
        plane.bytes.resize(plane.stride * (p == 0 ? height : height / 2));
        for (std::size_t i = 0; i < plane.bytes.size(); ++i)
            plane.bytes[i] = pixel_at(index, p, i);
    }
    return frame;
}

template <typename F>
ReadResult<F> checked_read(OutputReader<F>& reader, Deadline deadline) {
    auto result = reader.read({{}, deadline});
    if (const auto* error = std::get_if<Error>(&result))
        throw media_failure(*error);
    return result;
}

template <typename F>
F read_frame(OutputReader<F>& reader, Deadline deadline) {
    auto result = checked_read(reader, deadline);
    require(std::holds_alternative<F>(result), "unexpected early EOS");
    return std::get<F>(std::move(result));
}

void check_meta(const FrameMeta& actual, const FrameMeta& expected) {
    require(actual.sequence == expected.sequence && actual.dropped_before == 0 &&
            actual.pts == expected.pts && actual.duration == expected.duration,
            "unexpected sequence, gap, PTS or duration");
}

void run() {
    // Hold one second in each queue so this example can feed and consume on one thread.
    const LocalPortLimits pcm_limits{audio_blocks, audio_blocks * samples_per_block * sizeof(std::int16_t), 1s};
    const LocalPortLimits i420_limits{video_frames, video_frames * width * height * 3 / 2, {}};
    auto pcm_in = unwrap(make_local_input<AudioFrame>(pcm_limits));
    auto pcm_out = unwrap(make_local_output<AudioFrame>(pcm_limits));
    auto video_in = unwrap(make_local_input<VideoFrame>(i420_limits));
    auto video_out = unwrap(make_local_output<VideoFrame>(i420_limits));

    for (int i = 0; i < audio_blocks; ++i) unwrap(pcm_in.feeder->submit(make_pcm(i)));
    for (int i = 0; i < video_frames; ++i) unwrap(video_in.feeder->submit(make_i420(i)));
    pcm_in.feeder->seal();
    video_in.feeder->seal();

    SessionConfig config;
    config.audio.emplace();
    config.audio->stream_id = "pcm";
    config.audio->clock_id = "synthetic";
    config.audio->source = std::move(pcm_in.source);
    config.audio->nodes.push_back(std::make_unique<HalfGain>());
    config.audio->sink = std::move(pcm_out.sink);
    config.video.emplace();
    config.video->stream_id = "i420";
    config.video->clock_id = "synthetic";
    config.video->source = std::move(video_in.source);
    config.video->nodes.push_back(std::make_unique<Brighten>());
    config.video->sink = std::move(video_out.sink);
    auto session = unwrap(Session::create(std::move(config)));
    const auto deadline = Clock::now() + 5s;
    unwrap(session->start());
    auto result = session->wait_until(deadline);
    auto report = std::get_if<std::shared_ptr<const SessionReport>>(&result);
    require(report && *report, "timed out waiting for session");
    if ((*report)->first_error) throw media_failure(*(*report)->first_error);
    require((*report)->outcome == SessionOutcome::eos, "expected natural end of stream");

    for (int i = 0; i < audio_blocks; ++i) {
        auto frame = read_frame(*pcm_out.reader, deadline);
        check_meta(frame.meta, frame_time(i, audio_blocks));
        require(frame.samples.size() == samples_per_block, "unexpected PCM block size");
        for (int j = 0; j < samples_per_block; ++j)
            require(frame.samples[j] == sample_at(i, j) / 2, "wrong PCM sample");
    }
    for (int i = 0; i < video_frames; ++i) {
        auto frame = read_frame(*video_out.reader, deadline);
        check_meta(frame.meta, frame_time(i, video_frames));
        require(frame.width == width && frame.height == height, "wrong I420 dimensions");
        for (int p = 0; p < 3; ++p) {
            const auto& plane = frame.planes_i420[p];
            const auto expected_width = p == 0 ? width : width / 2;
            require(plane.stride == static_cast<std::size_t>(expected_width) &&
                    plane.bytes.size() == plane.stride * (p == 0 ? height : height / 2),
                    "wrong I420 layout");
            for (std::size_t j = 0; j < plane.bytes.size(); ++j) {
                const int original = pixel_at(i, p, j);
                const int expected = p == 0 ? std::min(original + 32, 235) : original;
                require(plane.bytes[j] == expected, "wrong I420 pixel");
            }
        }
    }
    require(std::holds_alternative<EndOfStream>(checked_read(*pcm_out.reader, deadline)), "missing PCM EOS");
    require(std::holds_alternative<EndOfStream>(checked_read(*video_out.reader, deadline)), "missing I420 EOS");
    std::cout << "Verified 50 PCM blocks (48000 samples), 30 I420 frames, timestamps and EOS.\n";
}
}  // namespace

int main() {
    try {
        run();
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "local_loopback: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
