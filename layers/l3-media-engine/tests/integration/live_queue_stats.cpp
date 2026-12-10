#include "media/local_ports.hpp"
#include "media/sample_processors.hpp"
#include "media/session.hpp"

#include <array>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>

namespace {
using namespace media;
using namespace std::chrono_literals;

template <class T> T require_value(Result<T> result) {
    if (auto* error = std::get_if<Error>(&result)) throw std::runtime_error(error->detail);
    return std::get<T>(std::move(result));
}

void submit(InputFeeder<AudioFrame>& feeder) {
    AudioFrame frame;
    frame.samples = {20};
    require_value(feeder.submit(std::move(frame)));
}

void test_live_queue_stats() {
    constexpr unsigned prefill = 4;
    constexpr unsigned frames_per_writer = 32;
    auto input = require_value(make_local_input<AudioFrame>(LocalPortLimits{2, 128, 20ms}));
    auto output = require_value(make_local_output<AudioFrame>(LocalPortLimits{1, 128, 20ms}));
    for (unsigned i = 0; i < prefill; ++i) submit(*input.feeder);
    if (input.feeder->stats().value().evicted != 2)
        throw std::runtime_error("expected two evictions before session startup");

    SessionConfig config;
    auto& lane = config.audio.emplace();
    lane.stream_id = "audio";
    lane.clock_id = "capture";
    lane.source = std::move(input.source);
    lane.nodes.push_back(std::make_unique<HalfGain>());
    lane.sink = std::move(output.sink);
    auto session = require_value(Session::create(std::move(config)));
    require_value(session->start());

    const auto deadline = Clock::now() + 5s;
    std::array<std::promise<void>, 2> first_submit;
    std::array first_frames{first_submit[0].get_future(), first_submit[1].get_future()};
    std::promise<void> live_frame_read;
    const auto reader_ready = live_frame_read.get_future().share();
    std::uint64_t next_sequence = 0, delivered = 0, gaps = 0;
    auto consumer = std::async(std::launch::async, [&] {
        for (auto& first_frame : first_frames) {
            if (first_frame.wait_until(deadline) != std::future_status::ready)
                throw std::runtime_error("producer did not submit its first live frame");
        }
        bool signalled = false;
        for (;;) {
            auto result = output.reader->read({{}, deadline});
            if (std::holds_alternative<EndOfStream>(result)) return;
            if (auto* error = std::get_if<Error>(&result)) throw std::runtime_error(error->detail);
            const auto& frame = std::get<AudioFrame>(result);
            if (frame.samples.size() != 1 || frame.samples.front() != 10)
                throw std::runtime_error("processed PCM did not reach the output reader");
            if (frame.meta.sequence < next_sequence ||
                frame.meta.sequence - next_sequence != frame.meta.dropped_before)
                throw std::runtime_error("published sequence disagrees with its recorded gap");
            next_sequence = frame.meta.sequence + 1;
            gaps += frame.meta.dropped_before;
            ++delivered;
            if (!signalled && frame.meta.sequence >= prefill) {
                signalled = true;
                live_frame_read.set_value();
            }
        }
    });

    // Both producers send a live frame, then wait for the reader to see live
    // traffic before submitting the rest. Each wait has a finite deadline.
    const auto produce = [&](unsigned index) {
        submit(*input.feeder);
        first_submit[index].set_value();
        if (reader_ready.wait_until(deadline) != std::future_status::ready)
            throw std::runtime_error("consumer did not observe live traffic");
        for (unsigned i = 1; i < frames_per_writer; ++i) submit(*input.feeder);
    };
    std::array writers{std::async(std::launch::async, produce, 0),
                       std::async(std::launch::async, produce, 1)};
    for (auto& writer : writers) writer.get();
    input.feeder->seal();
    consumer.get();

    const auto completion = session->wait_until(deadline);
    const auto* report = std::get_if<std::shared_ptr<const SessionReport>>(&completion);
    if (!report || (*report)->outcome != SessionOutcome::eos || (*report)->first_error)
        throw std::runtime_error("stream did not terminate with EOS");
    const auto in = input.feeder->stats().value();
    const auto out = output.reader->stats().value();
    const auto worker = session->stats().at(0);
    if (in.accepted != prefill + writers.size() * frames_per_writer ||
        next_sequence != in.accepted || in.accepted != delivered + gaps ||
        in.read != delivered || in.evicted != gaps || in.rejected || in.purged || in.queued_frames)
        throw std::runtime_error("ingress snapshot does not account for the frames received");
    if (out.accepted != delivered || out.read != delivered || out.evicted ||
        out.rejected || out.purged || out.queued_frames || worker.processor_dropped ||
        worker.frames_read != delivered || worker.writes_accepted != delivered)
        throw std::runtime_error("egress snapshot disagrees with the session or consumer");
}
}  // namespace

int main() {
    try {
        test_live_queue_stats();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
