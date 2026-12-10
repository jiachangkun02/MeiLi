#include "media/local_ports.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <future>
#include <iostream>
#include <latch>
#include <limits>
#include <string_view>
#include <thread>

namespace {

using namespace media;

#define CHECK(expr) do { \
    if (!(expr)) { std::cerr << __LINE__ << " failed: " #expr "\n"; return false; } \
} while (false)

bool success(const Status& result) { return std::holds_alternative<std::monostate>(result); }

template <class ResultType>
bool is_error(const ResultType& result, ErrorCode code) {
    const auto* error = std::get_if<Error>(&result);
    return error && error->code == code;
}

AudioFrame pcm(std::uint64_t sequence = 0) {
    AudioFrame frame;
    frame.meta.sequence = sequence;
    frame.samples.assign(960, static_cast<std::int16_t>(sequence));
    return frame;
}

// LOC-01
bool borrowed() {
    auto input = std::get<LocalInput<AudioFrame>>(make_local_input<AudioFrame>());
    std::array<std::int16_t, 4> pcm_data{17, -23, 42, -57};
    BorrowedFrame<AudioFrame> audio{};
    audio.meta.pts = Microseconds{211};
    audio.meta.duration = Microseconds{83};
    audio.samples = pcm_data;
    CHECK(success(input.feeder->submit_copy(audio)));
    pcm_data.fill(0);
    CHECK(success(input.source->open({})));
    auto samples = std::get<AudioFrame>(input.source->read({}));
    CHECK(samples.meta.pts == Microseconds{211});
    CHECK(samples.meta.duration == Microseconds{83});
    CHECK(samples.samples == (std::vector<std::int16_t>{17, -23, 42, -57}));
    audio.channels = 2;
    CHECK(is_error(input.feeder->submit_copy(audio), ErrorCode::unsupported_format));
    audio.channels = 1;
    audio.samples = {};
    CHECK(is_error(input.feeder->submit_copy(audio), ErrorCode::invalid_frame));

    auto pictures = std::get<LocalInput<VideoFrame>>(make_local_input<VideoFrame>());
    std::array<std::uint8_t, 12> luma{1, 2, 3, 4, 101, 102, 5, 6, 7, 8, 103, 104};
    std::array<std::uint8_t, 3> chroma_u{9, 10, 105};
    std::array<std::uint8_t, 4> chroma_v{11, 12, 106, 107};
    auto expected_y = luma;
    auto expected_u = chroma_u;
    auto expected_v = chroma_v;
    BorrowedFrame<VideoFrame> video{};
    video.meta.pts = Microseconds{33'333};
    video.meta.duration = Microseconds{33'334};
    video.width = 4;
    video.height = 2;
    video.planes_i420 = {{{6, luma}, {3, chroma_u}, {4, chroma_v}}};
    CHECK(success(pictures.feeder->submit_copy(video)));
    luma.fill(0);
    chroma_u.fill(0);
    chroma_v.fill(0);
    CHECK(success(pictures.source->open({})));
    auto retained = std::get<VideoFrame>(pictures.source->read({}));
    CHECK(retained.meta.pts == Microseconds{33'333});
    CHECK(retained.meta.duration == Microseconds{33'334});
    CHECK(retained.width == 4 && retained.height == 2);
    CHECK(retained.planes_i420[0].stride == 6 && retained.planes_i420[1].stride == 3 &&
          retained.planes_i420[2].stride == 4);
    CHECK(std::ranges::equal(retained.planes_i420[0].bytes, expected_y));
    CHECK(std::ranges::equal(retained.planes_i420[1].bytes, expected_u));
    CHECK(std::ranges::equal(retained.planes_i420[2].bytes, expected_v));
    video.planes_i420[2].stride = 6;
    CHECK(is_error(pictures.feeder->submit_copy(video), ErrorCode::invalid_frame));
    video.planes_i420[2].stride = 4;
    video.planes_i420[0].stride = std::numeric_limits<std::size_t>::max();
    CHECK(is_error(pictures.feeder->submit_copy(video), ErrorCode::invalid_frame));

    const std::vector<std::uint8_t> large_luma(max_i420_bytes - 2);
    video.planes_i420[0] = {large_luma.size() / 2, large_luma};
    CHECK(is_error(pictures.feeder->submit_copy(video), ErrorCode::unsupported_format));
    CHECK(is_error(pictures.source->read({{}, Clock::now()}), ErrorCode::deadline_exceeded));
    return true;
}

// LOC-02
bool ingress() {
    CHECK(is_error(make_local_input<AudioFrame>(LocalPortLimits{0, 1920, Microseconds{20'000}}),
                   ErrorCode::invalid_config));
    auto input = std::get<LocalInput<AudioFrame>>(make_local_input<AudioFrame>(
        LocalPortLimits{2, 3840, Microseconds{40'000}}));
    for (std::uint64_t value = 0; value < 5; ++value) {
        CHECK(success(input.feeder->submit(pcm(value))));
    }
    input.feeder->seal();
    CHECK(is_error(input.feeder->submit(pcm(5)), ErrorCode::invalid_state));
    CHECK(success(input.source->open({})));
    auto first = std::get<AudioFrame>(input.source->read({}));
    auto last = std::get<AudioFrame>(input.source->read({}));
    CHECK(first.meta.sequence == 3 && first.meta.dropped_before == 3 && first.samples.front() == 3);
    CHECK(last.meta.sequence == 4 && last.meta.dropped_before == 0 && last.samples.front() == 4);
    CHECK(std::holds_alternative<EndOfStream>(input.source->read({})));
    CHECK(std::holds_alternative<EndOfStream>(input.source->read({})));
    CHECK(success(input.source->close({})) && success(input.source->close({})));

    auto interrupted = std::get<LocalInput<AudioFrame>>(make_local_input<AudioFrame>());
    CHECK(success(interrupted.source->open({})));
    interrupted.source->interrupt();
    CHECK(is_error(interrupted.source->read({}), ErrorCode::operation_aborted));
    CHECK(is_error(interrupted.feeder->submit(pcm()), ErrorCode::operation_aborted));
    return true;
}

// Custom handles written before queue statistics were added remain usable.
class UninstrumentedFeeder final : public InputFeeder<AudioFrame> {
public:
    Status submit(AudioFrame) override { return std::monostate{}; }
    Status submit_copy(BorrowedFrame<AudioFrame>) override { return std::monostate{}; }
    void seal() noexcept override {}
    void fail(Error) override {}
};

class UninstrumentedReader final : public OutputReader<VideoFrame> {
public:
    ReadResult<VideoFrame> read(Operation) override { return EndOfStream{}; }
};

bool input_queue_stats() {
    CHECK(!UninstrumentedFeeder{}.stats().has_value());
    auto input = std::get<LocalInput<AudioFrame>>(make_local_input<AudioFrame>(
        LocalPortLimits{1, 3840, Microseconds{40'000}}));
    const auto initial = input.feeder->stats();
    CHECK(initial && initial->queued_frames == 0 && initial->oldest_age == Microseconds::zero());

    CHECK(success(input.feeder->submit(pcm())));
    auto replacement = pcm(1);
    const auto replacement_bytes = payload_bytes(replacement);
    const auto before_replacement = Clock::now();
    CHECK(success(input.feeder->submit(std::move(replacement))));
    const auto after_replacement = Clock::now();
    CHECK(is_error(input.feeder->submit_copy({}), ErrorCode::invalid_frame));
    input.feeder->seal();
    CHECK(is_error(input.feeder->submit(pcm(2)), ErrorCode::invalid_state));
    const auto before_snapshot = Clock::now();
    const auto full = input.feeder->stats();
    CHECK(full && full->queued_frames == 1 && full->queued_bytes == replacement_bytes);
    CHECK(full->queued_audio_time == Microseconds{20'000});
    CHECK(full->oldest_age >= std::chrono::duration_cast<Microseconds>(before_snapshot - after_replacement));
    CHECK(full->oldest_age <= std::chrono::duration_cast<Microseconds>(Clock::now() - before_replacement));
    CHECK(full->accepted == 2 && full->evicted == 1 && full->rejected == 1 && full->read == 0);

    CHECK(success(input.source->open({})));
    auto delivered = std::get<AudioFrame>(input.source->read({}));
    CHECK(delivered.meta.sequence == 1 && delivered.meta.dropped_before == 1);
    CHECK(std::holds_alternative<EndOfStream>(input.source->read({})));
    CHECK(success(input.source->close({})));
    input.source.reset();
    const auto empty = input.feeder->stats();
    CHECK(empty && empty->accepted == 2 && empty->read == 1 && empty->evicted == 1);
    CHECK(empty->rejected == 1 && empty->purged == 0);
    CHECK(empty->queued_frames == 0 && empty->queued_bytes == 0);
    CHECK(empty->oldest_age == Microseconds::zero() && empty->queued_audio_time == Microseconds::zero());
    CHECK(initial->accepted == 0 && full->queued_frames == 1 && full->read == 0);
    return true;
}

bool output_queue_stats() {
    CHECK(!UninstrumentedReader{}.stats().has_value());
    auto output = std::get<LocalOutput<VideoFrame>>(make_local_output<VideoFrame>());
    CHECK(success(output.sink->open({})));
    std::array<std::size_t, 2> weights{};
    for (std::size_t index = 0; index < weights.size(); ++index) {
        VideoFrame frame;
        frame.meta.sequence = index;
        frame.width = 2;
        frame.height = 2;
        frame.planes_i420 = {{{3, {10, 10, 0, 10, 10, 0}}, {1, {20}}, {1, {30}}}};
        frame.planes_i420[0].bytes.reserve(16 + index);
        weights[index] = payload_bytes(frame);
        CHECK(success(output.sink->write(std::move(frame), {})));
    }
    const auto full = output.reader->stats();
    CHECK(full && full->queued_frames == 2 && full->queued_bytes == weights[0] + weights[1]);
    CHECK(full->queued_audio_time == Microseconds::zero() && full->read == 0);
    CHECK(std::get<VideoFrame>(output.reader->read()).meta.sequence == 0);
    const auto partial = output.reader->stats();
    CHECK(partial && partial->queued_frames == 1 && partial->queued_bytes == weights[1]);
    CHECK(partial->accepted == 2 && partial->read == 1 && partial->purged == 0);

    CHECK(std::get<NativeTail>(output.sink->discard({})) == NativeTail::cleared);
    CHECK(success(output.sink->close({})));
    output.sink.reset();
    CHECK(is_error(output.reader->read(), ErrorCode::operation_aborted));
    const auto empty = output.reader->stats();
    CHECK(empty && empty->accepted == 2 && empty->read == 1 && empty->purged == 1);
    CHECK(empty->evicted == 0 && empty->rejected == 0);
    CHECK(empty->queued_frames == 0 && empty->queued_bytes == 0 && empty->oldest_age == Microseconds::zero());
    CHECK(full->queued_frames == 2 && full->read == 0);
    return true;
}

class FailureListener final : public PortEvents {
public:
    void report_failure(Error error) noexcept override {
        if (error.code == ErrorCode::adapter_failed && error.detail == "input stopped") ++calls;
    }
    std::atomic<unsigned> calls{0};
};

class BlockingFailureListener final : public PortEvents {
public:
    void report_failure(Error) noexcept override {
        entered.count_down();
        release.wait();
    }

    std::latch entered{1};
    std::latch release{1};
};

bool notification_close() {
    auto input = std::get<LocalInput<AudioFrame>>(make_local_input<AudioFrame>());
    const auto listener = std::make_shared<BlockingFailureListener>();
    CHECK(success(input.source->open({{}, listener})));
    std::jthread failing([&] { input.feeder->fail({ErrorCode::adapter_failed, "input stopped"}); });
    listener->entered.wait();

    const auto by_deadline = input.source->close({{}, Clock::now() + std::chrono::milliseconds{5}});
    std::stop_source cancel;
    cancel.request_stop();
    const auto cancelled = input.source->close({cancel.get_token()});
    listener->release.count_down();
    failing.join();

    CHECK(is_error(by_deadline, ErrorCode::deadline_exceeded));
    CHECK(is_error(cancelled, ErrorCode::operation_aborted));
    CHECK(success(input.source->close({})));
    CHECK(success(input.source->close({})));
    CHECK(is_error(input.feeder->submit(pcm()), ErrorCode::adapter_failed));
    return true;
}

bool input_failure() {
    auto input = std::get<LocalInput<AudioFrame>>(make_local_input<AudioFrame>());
    const auto listener = std::make_shared<FailureListener>();
    CHECK(success(input.source->open({{}, listener})));

    std::promise<ReadResult<AudioFrame>> read;
    auto result = read.get_future();
    std::latch reader_started(1);
    std::jthread receiving([&] {
        reader_started.count_down();
        read.set_value(input.source->read({}));
    });
    reader_started.wait();
    input.feeder->fail({ErrorCode::adapter_failed, "input stopped"});
    input.feeder->fail({ErrorCode::processor_failed, "ignored second failure"});
    CHECK(is_error(result.get(), ErrorCode::adapter_failed));
    CHECK(listener->calls == 1 && success(input.source->close({})));
    input.source.reset();
    CHECK(is_error(input.feeder->submit(pcm()), ErrorCode::adapter_failed));
    return true;
}

// LOC-03
bool egress() {
    auto output = std::get<LocalOutput<AudioFrame>>(make_local_output<AudioFrame>(
        LocalPortLimits{1, 1920, Microseconds{20'000}}));
    CHECK(success(output.sink->open({})));
    CHECK(is_error(output.reader->read({{}, Clock::now()}), ErrorCode::deadline_exceeded));
    std::stop_source reader_cancel;
    reader_cancel.request_stop();
    CHECK(is_error(output.reader->read({reader_cancel.get_token()}), ErrorCode::operation_aborted));
    CHECK(success(output.sink->write(pcm(7), {})));
    std::stop_source stop;
    std::promise<Status> blocked;
    auto writing = blocked.get_future();
    std::latch writer_started(1);
    std::jthread writer([&] {
        writer_started.count_down();
        blocked.set_value(output.sink->write(pcm(8), {stop.get_token()}));
    });
    writer_started.wait();
    stop.request_stop();
    CHECK(is_error(writing.get(), ErrorCode::operation_aborted));

    CHECK(success(output.sink->drain({})));
    CHECK(success(output.sink->close({})) && success(output.sink->close({})));
    output.sink.reset();
    auto retained = std::get<AudioFrame>(output.reader->read());
    CHECK(retained.meta.sequence == 7 && retained.samples.front() == 7);
    CHECK(std::holds_alternative<EndOfStream>(output.reader->read()));
    CHECK(std::holds_alternative<EndOfStream>(output.reader->read()));

    // Releasing a reader after it consumed every accepted frame is a completed drain.
    auto consumed = std::get<LocalOutput<AudioFrame>>(make_local_output<AudioFrame>());
    CHECK(success(consumed.sink->open({})));
    CHECK(success(consumed.sink->write(pcm(1), {})));
    CHECK(std::get<AudioFrame>(consumed.reader->read()).meta.sequence == 1);
    consumed.reader.reset();
    CHECK(success(consumed.sink->drain({})));

    // The last accepted frame was purged when the reader disappeared before drain.
    auto abandoned = std::get<LocalOutput<AudioFrame>>(make_local_output<AudioFrame>());
    CHECK(success(abandoned.sink->open({})));
    CHECK(success(abandoned.sink->write(pcm(1), {})));
    abandoned.reader.reset();
    CHECK(is_error(abandoned.sink->drain({}), ErrorCode::operation_aborted));
    CHECK(success(abandoned.sink->close({})));

    auto purged = std::get<LocalOutput<AudioFrame>>(make_local_output<AudioFrame>(
        LocalPortLimits{1, 1920, Microseconds{20'000}}));
    CHECK(success(purged.sink->open({})));
    CHECK(success(purged.sink->write(pcm(1), {})));
    std::promise<Status> interrupted;
    auto woken = interrupted.get_future();
    std::latch discard_writer_started(1);
    std::jthread discard_writer([&] {
        discard_writer_started.count_down();
        interrupted.set_value(purged.sink->write(pcm(2), {}));
    });
    discard_writer_started.wait();
    purged.sink->interrupt();
    CHECK(is_error(purged.sink->drain({}), ErrorCode::operation_aborted));
    CHECK(is_error(woken.get(), ErrorCode::operation_aborted));
    CHECK(std::get<NativeTail>(purged.sink->discard({})) == NativeTail::cleared);
    CHECK(is_error(purged.reader->read(), ErrorCode::operation_aborted));

    auto discarded = std::get<LocalOutput<AudioFrame>>(make_local_output<AudioFrame>());
    CHECK(success(discarded.sink->open({})));
    std::promise<ReadResult<AudioFrame>> empty;
    auto reading = empty.get_future();
    std::latch discard_reader_started(1);
    std::jthread discard_reader([&] {
        discard_reader_started.count_down();
        empty.set_value(discarded.reader->read());
    });
    discard_reader_started.wait();
    CHECK(std::get<NativeTail>(discarded.sink->discard({})) == NativeTail::cleared);
    CHECK(is_error(reading.get(), ErrorCode::operation_aborted));
    return input_failure();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return EXIT_FAILURE;
    const std::string_view name(argv[1]);
    if (name == "borrowed") return borrowed() ? EXIT_SUCCESS : EXIT_FAILURE;
    if (name == "ingress") return ingress() ? EXIT_SUCCESS : EXIT_FAILURE;
    if (name == "egress") return egress() ? EXIT_SUCCESS : EXIT_FAILURE;
    if (name == "input_queue_stats") return input_queue_stats() ? EXIT_SUCCESS : EXIT_FAILURE;
    if (name == "output_queue_stats") return output_queue_stats() ? EXIT_SUCCESS : EXIT_FAILURE;
    if (name == "notification_close") return notification_close() ? EXIT_SUCCESS : EXIT_FAILURE;
    return EXIT_FAILURE;
}
