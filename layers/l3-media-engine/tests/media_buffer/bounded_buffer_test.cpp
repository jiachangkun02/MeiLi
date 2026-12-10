#include "bounded_buffer.hpp"

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <future>
#include <iostream>
#include <latch>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {

using namespace media;
using namespace std::chrono_literals;

void check(bool condition, const char* description) {
    if (!condition) {
        throw std::runtime_error(description);
    }
}

template<class T>
void check_error(const T& result, ErrorCode code) {
    const auto* error = std::get_if<Error>(&result);
    check(error && error->code == code, "unexpected operation result");
}

template<class F>
auto queue(OverflowPolicy policy, BufferLimits limits = default_buffer_limits<F>(),
           BufferSide side = BufferSide::ingress) {
    return std::get<std::unique_ptr<BoundedBuffer<F>>>(
        BoundedBuffer<F>::create(side, policy, limits));
}

AudioFrame audio(std::size_t samples = 960, std::uint64_t sequence = 0) {
    AudioFrame frame;
    frame.meta.sequence = sequence;
    frame.samples.resize(samples);
    return frame;
}

VideoFrame video(std::size_t padding = 0) {
    VideoFrame frame;
    frame.width = 640;
    frame.height = 360;
    for (std::size_t index = 0; index < frame.planes_i420.size(); ++index) {
        const auto width = index == 0 ? frame.width : frame.width / 2;
        const auto height = index == 0 ? frame.height : frame.height / 2;
        auto& plane = frame.planes_i420[index];
        plane.stride = width + padding;
        plane.bytes.resize(plane.stride * height);
    }
    return frame;
}

template<class F>
void verify_capacity(F (*make_frame)(), std::size_t retained) {
    auto buffer = queue<F>(OverflowPolicy::drop_oldest);
    for (std::uint64_t index = 0; index < 10; ++index) {
        const auto ack = std::get<EnqueueAck>(buffer->try_push(make_frame()));
        check(ack.sequence == index, "ingress must assign admission order");
        check(ack.evicted == (index >= retained ? 1U : 0U), "wrong eviction ack");
    }
    const auto before = buffer->stats();
    check(before.queued_frames == retained, "frame limit exceeded");
    check(before.queued_bytes <= default_buffer_limits<F>().payload_bytes,
          "byte limit exceeded");
    check(before.evicted == 10 - retained, "wrong eviction count");
    for (std::uint64_t index = 10 - retained; index < 10; ++index) {
        const auto frame = std::get<F>(buffer->read({}));
        check(frame.meta.sequence == index, "did not preserve FIFO");
        check(frame.meta.dropped_before == (index == 10 - retained ? index : 0),
              "loss marker not attached to next frame");
    }
}

void caps_and_gaps() {
    verify_capacity<AudioFrame>([] { return audio(); }, 5);
    verify_capacity<VideoFrame>([] { return video(); }, 2);

    auto time_limited = queue<AudioFrame>(OverflowPolicy::drop_oldest, {5, 9600, 30ms});
    std::get<EnqueueAck>(time_limited->try_push(audio()));
    std::get<EnqueueAck>(time_limited->try_push(audio(480)));
    check(time_limited->stats().queued_audio_time == 30ms, "expected exact sample budget");
    auto last = audio(1);
    last.meta.duration = 21us;
    const auto after_limit = std::get<EnqueueAck>(time_limited->try_push(std::move(last)));
    check(after_limit.evicted == 1, "use sample count, independent of metadata duration");
    check(time_limited->stats().queued_audio_time == 10020us, "wrong effective audio time");

    auto padded = video(16);
    const auto padded_size = payload_bytes(padded);
    auto bytes_limited = queue<VideoFrame>(OverflowPolicy::drop_oldest,
                                          {5, 2 * payload_bytes(video()), std::nullopt});
    std::get<EnqueueAck>(bytes_limited->try_push(video()));
    const auto bytes_ack = std::get<EnqueueAck>(bytes_limited->try_push(std::move(padded)));
    check(bytes_ack.evicted == 1 && bytes_limited->stats().queued_bytes == padded_size,
          "track actual bytes including I420 stride padding");

    auto multi_eviction = queue<AudioFrame>(OverflowPolicy::drop_oldest, {5, 9600, 50ms});
    for (int index = 0; index < 5; ++index) {
        auto half = audio(480);
        half.meta.dropped_before = index == 0 ? 3U : 0U;
        std::get<EnqueueAck>(multi_eviction->try_push(std::move(half)));
    }
    const auto evictions = std::get<EnqueueAck>(multi_eviction->try_push(audio()));
    check(evictions.evicted == 2 && multi_eviction->stats().evicted == 2,
          "a duration limit can evict multiple frames per insertion");
    const auto head = std::get<AudioFrame>(multi_eviction->read({}));
    check(head.meta.sequence == 2 && head.meta.dropped_before == 5,
          "multiple evictions must preserve incoming gap markers");
}

void reject_without_eviction() {
    check_error(BoundedBuffer<AudioFrame>::create(BufferSide::ingress,
                    OverflowPolicy::wait, {0, 1920, 20ms}), ErrorCode::invalid_config);
    check_error(BoundedBuffer<VideoFrame>::create(BufferSide::ingress,
                    OverflowPolicy::wait, {1, 1920, 20ms}), ErrorCode::invalid_config);
    const auto maximum = std::numeric_limits<std::size_t>::max();
    check_error(BoundedBuffer<AudioFrame>::create(BufferSide::ingress,
                    OverflowPolicy::wait, {maximum, 1920, 20ms}), ErrorCode::invalid_config);
    check_error(BoundedBuffer<VideoFrame>::create(BufferSide::ingress,
                    OverflowPolicy::wait, {maximum / 2, max_i420_bytes, std::nullopt}),
                ErrorCode::invalid_config);
    auto buffer = queue<AudioFrame>(OverflowPolicy::drop_oldest, {1, 960, 20ms});
    check_error(buffer->try_push(audio(500)), ErrorCode::capacity_exceeded);
    check_error(buffer->try_push(audio(0)), ErrorCode::invalid_frame);
    check_error(buffer->push(audio(480), {}), ErrorCode::invalid_state);
    const auto first = std::get<EnqueueAck>(buffer->try_push(audio(480)));
    check(first.sequence == 0, "rejected submission used an ingress sequence");
    check_error(buffer->try_push(audio(500)), ErrorCode::capacity_exceeded);
    auto oversized_allocation = audio(480);
    oversized_allocation.samples.reserve(500);
    check_error(buffer->try_push(std::move(oversized_allocation)), ErrorCode::capacity_exceeded);
    check(buffer->stats().evicted == 0 && buffer->stats().queued_frames == 1,
          "a frame that cannot fit disturbed backlog");
    check(std::get<AudioFrame>(buffer->read({})).meta.sequence == 0, "changed queued frame");
    check(std::get<EnqueueAck>(buffer->try_push(audio(480))).sequence == 1,
          "changes next sequence after rejection");

    auto egress = queue<AudioFrame>(OverflowPolicy::drop_oldest, {1, 1920, 20ms}, BufferSide::egress);
    check(std::get<EnqueueAck>(egress->try_push(audio(960, 40))).sequence == 40,
          "egress must preserve sequence");
    check_error(egress->try_push(audio(960, 40)), ErrorCode::invalid_frame);
    check_error(egress->try_push(audio(960, 12)), ErrorCode::invalid_frame);
    check(egress->stats().evicted == 0 && egress->stats().queued_frames == 1,
          "invalid egress sequence disturbed backlog");
    check(std::get<EnqueueAck>(egress->try_push(audio(960, 42))).sequence == 42,
          "egress must accept upstream gap");

    auto waiting_egress = queue<AudioFrame>(OverflowPolicy::wait, {1, 1920, 20ms}, BufferSide::egress);
    std::get<EnqueueAck>(waiting_egress->push(audio(960, 40), {}));
    const Operation until_deadline{{}, Clock::now() + 50ms};
    check_error(waiting_egress->push(audio(960, 40), until_deadline), ErrorCode::invalid_frame);
    check_error(waiting_egress->push(audio(960, 39), until_deadline), ErrorCode::invalid_frame);
    check(waiting_egress->stats().queued_frames == 1, "invalid sequence disturbed waiting queue");

    auto timeline = queue<AudioFrame>(OverflowPolicy::drop_oldest, {2, 3840, 40ms});
    auto known = audio();
    known.meta.pts = 30ms;
    std::get<EnqueueAck>(timeline->try_push(std::move(known)));
    std::get<EnqueueAck>(timeline->try_push(audio()));
    auto backward = audio();
    backward.meta.pts = 29ms;
    check_error(timeline->try_push(std::move(backward)), ErrorCode::invalid_frame);
    check(timeline->stats().evicted == 0 && timeline->stats().queued_frames == 2,
          "PTS validation disturbed queued frames");
    auto equal = audio();
    equal.meta.pts = 30ms;
    check(std::get<EnqueueAck>(timeline->try_push(std::move(equal))).sequence == 2,
          "PTS rejection advanced sequence or rejected equal PTS");
}

void wait_and_cancel() {
    auto buffer = queue<AudioFrame>(OverflowPolicy::wait, {1, 1920, 20ms});
    check_error(buffer->try_push(audio()), ErrorCode::invalid_state);
    std::get<EnqueueAck>(buffer->push(audio(), {}));
    {
        std::latch started{1};
        auto writer = std::async(std::launch::async, [&] {
            started.count_down();
            return buffer->push(audio(), {});
        });
        started.wait();
        check(writer.wait_for(0ms) == std::future_status::timeout, "full queue did not wait");
        check(std::get<AudioFrame>(buffer->read({})).meta.sequence == 0, "initial order");
        check(std::get<EnqueueAck>(writer.get()).sequence == 1, "writer was not admitted");
    }
    std::stop_source stop;
    std::latch started{1};
    auto writer = std::async(std::launch::async, [&] {
        started.count_down();
        return buffer->push(audio(), {stop.get_token(), Deadline::max()});
    });
    started.wait();
    stop.request_stop();
    check_error(writer.get(), ErrorCode::operation_aborted);
    check_error(buffer->push(audio(), {{}, Clock::now() - 1ms}), ErrorCode::deadline_exceeded);
    check_error(buffer->read({stop.get_token(), Deadline::max()}), ErrorCode::operation_aborted);
    check(buffer->stats().accepted == 2 && buffer->stats().read == 1, "cancellation mutated backlog");
    check(std::get<AudioFrame>(buffer->read({})).meta.sequence == 1, "wrong frame after cancellation");
}

void seal_and_abort() {
    auto buffer = queue<AudioFrame>(OverflowPolicy::wait, {1, 1920, 20ms});
    std::get<EnqueueAck>(buffer->push(audio(), {}));
    std::latch writing{1};
    auto writer = std::async(std::launch::async, [&] {
        writing.count_down();
        return buffer->push(audio(), {});
    });
    writing.wait();
    buffer->seal();
    check_error(writer.get(), ErrorCode::invalid_state);
    check(std::get<AudioFrame>(buffer->read({})).meta.sequence == 0, "seal purged backlog");
    check(std::holds_alternative<EndOfStream>(buffer->read({})), "missing EOS");
    buffer->abort();
    check(std::holds_alternative<EndOfStream>(buffer->read({})), "EOS did not stick");

    auto empty = queue<AudioFrame>(OverflowPolicy::wait);
    std::latch reading{1};
    auto reader = std::async(std::launch::async, [&] {
        reading.count_down();
        return empty->read({});
    });
    reading.wait();
    empty->seal();
    check(std::holds_alternative<EndOfStream>(reader.get()), "seal did not wake empty reader");

    auto interleaved = queue<AudioFrame>(OverflowPolicy::drop_oldest);
    std::get<EnqueueAck>(interleaved->try_push(audio()));
    interleaved->seal();
    std::barrier race{2};
    auto reader2 = std::async(std::launch::async, [&] {
        race.arrive_and_wait();
        return interleaved->read({});
    });
    race.arrive_and_wait();
    interleaved->abort();
    const auto read_result = reader2.get();
    const auto stats = interleaved->stats();
    if (std::holds_alternative<AudioFrame>(read_result)) {
        check(stats.read == 1 && stats.purged == 0, "double-accounted delivered frame");
    } else {
        check_error(read_result, ErrorCode::operation_aborted);
        check(stats.read == 0 && stats.purged == 1, "double-accounted purged frame");
    }
    check_error(interleaved->read({}), ErrorCode::operation_aborted);
}

void failure_and_sideband() {
    auto buffer = queue<AudioFrame>(OverflowPolicy::wait);
    std::get<EnqueueAck>(buffer->push(audio(), {}));
    buffer->seal();
    buffer->fail({ErrorCode::adapter_failed, "first"});
    buffer->fail({ErrorCode::processor_failed, "late"});
    check(buffer->stats().purged == 1 && buffer->stats().queued_frames == 0,
          "failure retained stale media");
    const auto failed_read = buffer->read({});
    check_error(failed_read, ErrorCode::adapter_failed);
    check(std::get<Error>(failed_read).detail == "first", "failure lost first cause");
    check_error(buffer->push(audio(), {}), ErrorCode::adapter_failed);
    check(buffer->failure()->detail == "first", "sideband lost first cause");

    auto eos = queue<AudioFrame>(OverflowPolicy::wait, default_buffer_limits<AudioFrame>(), BufferSide::egress);
    std::get<EnqueueAck>(eos->push(audio(), {}));
    std::get<AudioFrame>(eos->read({}));
    eos->seal();
    check(std::holds_alternative<EndOfStream>(eos->read({})), "expected end of output");
    eos->fail({ErrorCode::adapter_failed, "publication failed after acceptance"});
    check(std::holds_alternative<EndOfStream>(eos->read({})), "late fault changed observed EOS");
    check(eos->failure() && eos->failure()->code == ErrorCode::adapter_failed,
          "late publication failure was hidden");

    auto source_eos = queue<AudioFrame>(OverflowPolicy::wait);
    source_eos->seal();
    check(std::holds_alternative<EndOfStream>(source_eos->read({})), "expected end of input");
    source_eos->fail({ErrorCode::adapter_failed, "old input callback"});
    check(!source_eos->failure(), "completed input reported a late failure");
    check(std::holds_alternative<EndOfStream>(source_eos->read({})), "late input failure changed EOS");

    for (const auto side : {BufferSide::ingress, BufferSide::egress}) {
        auto aborted = queue<AudioFrame>(OverflowPolicy::wait, default_buffer_limits<AudioFrame>(), side);
        aborted->abort();
        aborted->fail({ErrorCode::adapter_failed, "failure arrived after abort"});
        check(!aborted->failure(), "aborted queue reported a late failure");
        check_error(aborted->read({}), ErrorCode::operation_aborted);
    }

    auto empty = queue<AudioFrame>(OverflowPolicy::wait);
    std::latch reading{1};
    auto reader = std::async(std::launch::async, [&] {
        reading.count_down();
        return empty->read({});
    });
    reading.wait();
    empty->fail({ErrorCode::adapter_failed, "input failed"});
    check_error(reader.get(), ErrorCode::adapter_failed);
}

void move_and_parallel_order() {
    auto buffer = queue<AudioFrame>(OverflowPolicy::drop_oldest);
    auto owned = audio();
    const auto* original_payload = owned.samples.data();
    std::get<EnqueueAck>(buffer->try_push(std::move(owned)));
    check(std::get<AudioFrame>(buffer->read({})).samples.data() == original_payload,
          "queue copied its payload");

    std::array<std::array<std::uint64_t, 10>, 2> admissions{};
    std::barrier start{4};
    std::array<std::thread, 2> producers;
    for (std::size_t producer = 0; producer < producers.size(); ++producer) {
        producers[producer] = std::thread([&, producer] {
            start.arrive_and_wait();
            for (auto& sequence : admissions[producer]) {
                sequence = std::get<EnqueueAck>(buffer->try_push(audio())).sequence;
            }
        });
    }
    auto observer = std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        for (int observation = 0; observation < 32; ++observation) {
            const auto stats = buffer->stats();
            check(stats.queued_frames <= 5 && stats.queued_bytes <= 9600,
                  "concurrent queue observation exceeded configured bounds");
            check(stats.accepted == stats.read + stats.evicted + stats.queued_frames,
                  "concurrent queue observation did not form one consistent snapshot");
        }
    });
    start.arrive_and_wait();
    for (auto& producer : producers) {
        producer.join();
    }
    observer.get();
    std::array<std::uint64_t, 20> all{};
    std::ranges::copy(admissions[0], all.begin());
    std::ranges::copy(admissions[1], all.begin() + 10);
    std::ranges::sort(all);
    for (std::size_t index = 0; index < all.size(); ++index) {
        check(all[index] == index + 1, "callers got duplicate or missing sequences");
    }
    for (std::uint64_t sequence = 16; sequence <= 20; ++sequence) {
        const auto frame = std::get<AudioFrame>(buffer->read({}));
        check(frame.meta.sequence == sequence, "parallel producers broke FIFO");
        check(frame.meta.dropped_before == (sequence == 16 ? 15U : 0U), "inaccurate loss marker");
    }
    const auto stats = buffer->stats();
    check(stats.accepted == 21 && stats.read == 6 && stats.evicted == 15, "bad accounting");
}

void parallel_reader_and_eviction() {
    constexpr std::size_t rounds = 64;
    auto buffer = queue<AudioFrame>(OverflowPolicy::drop_oldest, {1, 1920, 20ms});
    std::get<EnqueueAck>(buffer->try_push(audio()));
    const auto initial = std::get<EnqueueAck>(buffer->try_push(audio()));
    check(initial.evicted == 1, "expected an eviction before reader starts");

    std::barrier round_start{3};
    std::array<std::size_t, 2> completed{};
    std::array<std::thread, 2> producers;
    for (std::size_t index = 0; index < producers.size(); ++index) {
        producers[index] = std::thread([&, index] {
            for (std::size_t round = 0; round < rounds; ++round) {
                round_start.arrive_and_wait();
                if (std::holds_alternative<EnqueueAck>(buffer->try_push(audio()))) {
                    ++completed[index];
                }
            }
        });
    }

    const Operation deadline{{}, Clock::now() + 2s};
    std::array<ReadResult<AudioFrame>, rounds> read_during_submission;
    for (auto& result : read_during_submission) {
        round_start.arrive_and_wait();
        result = buffer->read(deadline);
    }
    for (auto& producer : producers) {
        producer.join();
    }
    check(completed[0] == rounds && completed[1] == rounds, "parallel submission was rejected");

    std::uint64_t next_sequence = 0;
    std::uint64_t observed_drops = 0;
    const auto verify_frame = [&](const AudioFrame& frame) {
        check(frame.meta.sequence >= next_sequence, "read sequence was repeated or went backwards");
        check(frame.meta.dropped_before == frame.meta.sequence - next_sequence,
              "dropped_before does not match the sequence gap");
        observed_drops += frame.meta.dropped_before;
        next_sequence = frame.meta.sequence + 1;
    };
    for (const auto& result : read_during_submission) {
        verify_frame(std::get<AudioFrame>(result));
    }

    buffer->seal();
    auto final = buffer->read(deadline);
    if (const auto* frame = std::get_if<AudioFrame>(&final)) {
        verify_frame(*frame);
        final = buffer->read(deadline);
    }
    check(std::holds_alternative<EndOfStream>(final), "reader did not reach EOS after sealing");
    const auto stats = buffer->stats();
    check(stats.accepted == 2 + 2 * rounds && stats.accepted == stats.read + stats.evicted &&
          stats.evicted == observed_drops && next_sequence == stats.accepted,
          "accepted frames do not match read and evicted frames");
}

}  // namespace

int main(int argc, char** argv) {
    const std::array cases = {
        std::pair{"caps_and_gaps", caps_and_gaps},
        std::pair{"reject_without_eviction", reject_without_eviction},
        std::pair{"wait_and_cancel", wait_and_cancel},
        std::pair{"seal_and_abort", seal_and_abort},
        std::pair{"failure_and_sideband", failure_and_sideband},
        std::pair{"move_and_parallel_order", move_and_parallel_order},
        std::pair{"parallel_reader_and_eviction", parallel_reader_and_eviction},
    };
    try {
        check(argc == 2, "must specify one test case");
        for (const auto& [name, run] : cases) {
            if (name == std::string_view{argv[1]}) {
                run();
                return 0;
            }
        }
        check(false, "unknown test case");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
