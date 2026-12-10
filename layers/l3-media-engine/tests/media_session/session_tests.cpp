#include "media/sample_processors.hpp"
#include "media/session.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>

namespace {
using namespace media;
using namespace std::chrono_literals;

#define CHECK(expression) do { \
  if (!(expression)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << " failed: " #expression << '\n'; \
    std::abort(); \
  } \
} while (false)

class Event {
 public:
  void signal() {
    {
      const std::lock_guard lock(mutex_);
      signalled_ = true;
    }
    changed_.notify_all();
  }

  bool wait(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    return changed_.wait_until(lock, stop, Clock::now() + 5s, [this] { return signalled_; });
  }

  void wait() {
    CHECK(wait({}));
  }

 private:
  std::mutex mutex_;
  std::condition_variable_any changed_;
  bool signalled_ = false;
};

Error aborted() {
  return {ErrorCode::operation_aborted, "fake operation interrupted"};
}

template <class Frame>
struct Source final : FrameSource<Frame> {
  std::function<Status(OpenContext)> opening;
  std::function<ReadResult<Frame>(Operation)> reading;
  std::function<void()> sealing;
  std::function<void()> interrupting;
  std::function<Status(Operation)> closing;

  Status open(OpenContext context) override {
    return opening ? opening(std::move(context)) : Status{};
  }
  ReadResult<Frame> read(Operation op) override {
    if (reading) {
      return reading(op);
    }
    return EndOfStream{};
  }
  void seal() noexcept override { if (sealing) { sealing(); } }
  void interrupt() noexcept override { if (interrupting) { interrupting(); } }
  Status close(Operation op) override { return closing ? closing(op) : Status{}; }
};

template <class Frame>
struct Sink final : FrameSink<Frame> {
  std::function<Status(OpenContext)> opening;
  std::function<Status(Frame, Operation)> writing;
  std::function<Status(Operation)> draining;
  std::function<void()> interrupting;
  std::function<Result<NativeTail>(Operation)> discarding;
  std::function<Status(Operation)> closing;

  Status open(OpenContext context) override {
    return opening ? opening(std::move(context)) : Status{};
  }
  Status write(Frame frame, Operation op) override {
    return writing ? writing(std::move(frame), op) : Status{};
  }
  Status drain(Operation op) override { return draining ? draining(op) : Status{}; }
  void interrupt() noexcept override { if (interrupting) { interrupting(); } }
  Result<NativeTail> discard(Operation op) override {
    if (discarding) {
      return discarding(op);
    }
    return NativeTail::cleared;
  }
  Status close(Operation op) override { return closing ? closing(op) : Status{}; }
};

template <class Frame>
struct Node final : Processor<Frame> {
  std::function<Result<std::optional<Frame>>(Frame, Operation)> action;
  Result<std::optional<Frame>> process(Frame frame, Operation op) override {
    return action(std::move(frame), op);
  }
};

template <class Frame>
LaneSpec<Frame> lane(std::string id, std::unique_ptr<Source<Frame>> source,
                     std::unique_ptr<Sink<Frame>> sink) {
  return {std::move(id), "sample-clock", std::move(source), {}, std::move(sink)};
}

AudioFrame audio_frame(std::int64_t i) {
  AudioFrame frame;
  frame.meta = {static_cast<std::uint64_t>(i), Microseconds{i * 20'000}, 20ms, 0};
  frame.samples.resize(960, -2003);
  frame.samples[1] = 2003;
  return frame;
}

VideoFrame video_frame(std::int64_t i) {
  VideoFrame frame;
  const auto pts = i * 1'000'000 / 30;
  const auto end = (i + 1) * 1'000'000 / 30;
  frame.meta = {static_cast<std::uint64_t>(i), Microseconds{pts}, Microseconds{end - pts}, 0};
  frame.width = 4;
  frame.height = 2;
  frame.planes_i420 = {VideoPlane{5, {110, 250, 1, 203, 99, 202, 120, 130, 240, 77}},
                       VideoPlane{2, {90, 91}}, VideoPlane{2, {160, 161}}};
  return frame;
}

std::unique_ptr<Session> make_session(SessionConfig config) {
  auto result = Session::create(std::move(config));
  CHECK(std::holds_alternative<std::unique_ptr<Session>>(result));
  return std::get<std::unique_ptr<Session>>(std::move(result));
}

void start(Session& session) {
  CHECK(std::holds_alternative<std::monostate>(session.start()));
}

std::shared_ptr<const SessionReport> finish(Session& session) {
  auto result = session.wait_until(Clock::now() + 5s);
  CHECK(std::holds_alternative<std::shared_ptr<const SessionReport>>(result));
  return std::get<std::shared_ptr<const SessionReport>>(std::move(result));
}

void start_once() {
  Event open_entered;
  Event open_release;
  Event read_entered;
  Event read_release;
  std::atomic<int> source_opens = 0;
  std::atomic<int> sink_opens = 0;
  auto source = std::make_unique<Source<AudioFrame>>();
  auto sink = std::make_unique<Sink<AudioFrame>>();
  sink->opening = [&](OpenContext) -> Status { ++sink_opens; return {}; };
  source->opening = [&](OpenContext ctx) -> Status {
    CHECK(sink_opens == 1);
    ++source_opens;
    open_entered.signal();
    CHECK(open_release.wait(ctx.operation.stop));
    return {};
  };
  source->reading = [&](Operation op) -> ReadResult<AudioFrame> {
    read_entered.signal();
    CHECK(read_release.wait(op.stop));
    return EndOfStream{};
  };
  SessionConfig config;
  config.audio = lane("audio", std::move(source), std::move(sink));
  auto session = make_session(std::move(config));
  std::jthread first([&] { start(*session); });
  std::jthread second([&] { start(*session); });
  open_entered.wait();
  first.join();
  second.join();
  CHECK(session->state() == SessionState::starting);
  CHECK(std::holds_alternative<WaitTimedOut>(session->wait_until(Clock::now())));
  open_release.signal();
  read_entered.wait();
  CHECK(session->state() == SessionState::running);
  read_release.signal();
  CHECK(finish(*session)->outcome == SessionOutcome::eos);
  CHECK(source_opens == 1 && sink_opens == 1);
}

void sample_outputs() {
  Event video_blocked;
  Event release_video;
  Event audio_done;
  std::vector<AudioFrame> audio_output;
  std::vector<VideoFrame> video_output;
  auto audio_in = std::make_unique<Source<AudioFrame>>();
  auto audio_out = std::make_unique<Sink<AudioFrame>>();
  auto video_in = std::make_unique<Source<VideoFrame>>();
  auto video_out = std::make_unique<Sink<VideoFrame>>();
  audio_in->reading = [i = 0](Operation) mutable -> ReadResult<AudioFrame> {
    if (i == 50) {
      return EndOfStream{};
    }
    return audio_frame(i++);
  };
  video_in->reading = [i = 0](Operation) mutable -> ReadResult<VideoFrame> {
    if (i == 30) {
      return EndOfStream{};
    }
    return video_frame(i++);
  };
  audio_out->writing = [&](AudioFrame frame, Operation) -> Status {
    audio_output.push_back(std::move(frame));
    return {};
  };
  audio_out->draining = [&](Operation) -> Status { audio_done.signal(); return {}; };
  video_out->writing = [&](VideoFrame frame, Operation op) -> Status {
    video_blocked.signal();
    CHECK(release_video.wait(op.stop));
    video_output.push_back(std::move(frame));
    return {};
  };
  SessionConfig config;
  config.audio = lane("audio", std::move(audio_in), std::move(audio_out));
  config.video = lane("video", std::move(video_in), std::move(video_out));
  config.audio->nodes.push_back(std::make_unique<HalfGain>());
  config.video->nodes.push_back(std::make_unique<Brighten>());
  auto session = make_session(std::move(config));
  start(*session);
  video_blocked.wait();
  audio_done.wait();
  CHECK(audio_output.size() == 50);
  CHECK(session->state() == SessionState::running);
  release_video.signal();
  CHECK(finish(*session)->outcome == SessionOutcome::eos);
  const auto stats = session->stats();
  CHECK(stats[0].frames_read == 50 && stats[0].writes_accepted == 50);
  CHECK(stats[1].frames_read == 30 && stats[1].writes_accepted == 30);
  for (std::size_t i = 0; i < audio_output.size(); ++i) {
    const auto& frame = audio_output[i];
    CHECK(frame.meta.sequence == i && frame.meta.pts == Microseconds{i * 20'000});
    for (std::size_t j = 0; j < frame.samples.size(); ++j) {
      CHECK(frame.samples[j] == (j == 1 ? 1001 : -1001));
    }
  }
  const std::vector<std::uint8_t> expected_y{142, 235, 33, 235, 99, 234, 152, 162, 235, 77};
  CHECK(video_output.size() == 30);
  for (std::size_t i = 0; i < video_output.size(); ++i) {
    const auto& frame = video_output[i];
    const auto before = video_frame(static_cast<std::int64_t>(i));
    CHECK(frame.meta.sequence == i && frame.meta.pts == before.meta.pts);
    CHECK(frame.meta.duration == before.meta.duration && frame.planes_i420[0].bytes == expected_y);
    CHECK(frame.planes_i420[1].bytes == before.planes_i420[1].bytes);
    CHECK(frame.planes_i420[2].bytes == before.planes_i420[2].bytes);
  }

  for (bool invalid_node : {false, true}) {
    auto in = std::make_unique<Source<AudioFrame>>();
    auto out = std::make_unique<Sink<AudioFrame>>();
    in->reading = [i = 0](Operation) mutable -> ReadResult<AudioFrame> {
      if (i == 3) {
        return EndOfStream{};
      }
      auto frame = audio_frame(i++);
      if (i == 1) {
        frame.meta.pts = Microseconds{100};
      } else if (i == 2) {
        frame.meta.pts.reset();
      } else if (i == 3) {
        frame.meta.pts = Microseconds{1};
      }
      return frame;
    };
    SessionConfig negative;
    negative.audio = lane("audio", std::move(in), std::move(out));
    if (invalid_node) {
      auto node = std::make_unique<Node<AudioFrame>>();
      node->action = [](AudioFrame frame, Operation) -> Result<std::optional<AudioFrame>> {
        ++frame.meta.sequence;
        return std::optional<AudioFrame>(std::move(frame));
      };
      negative.audio->nodes.push_back(std::move(node));
    }
    auto failed = make_session(std::move(negative));
    start(*failed);
    auto report = finish(*failed);
    CHECK(report->outcome == SessionOutcome::failed);
    CHECK(report->first_error->code == (invalid_node ? ErrorCode::processor_failed
                                                    : ErrorCode::invalid_frame));
    CHECK(failed->stats()[0].writes_accepted == (invalid_node ? 0 : 2));
  }

  // Distinguish an invalid processor output from an invalid frame at the source.
  for (bool wrong_format : {false, true}) {
    auto source = std::make_unique<Source<AudioFrame>>();
    source->reading = [](Operation) -> ReadResult<AudioFrame> { return audio_frame(0); };
    auto node = std::make_unique<Node<AudioFrame>>();
    node->action = [wrong_format](AudioFrame frame, Operation) -> Result<std::optional<AudioFrame>> {
      if (wrong_format) frame.channels = 2;
      else frame.samples.clear();
      return std::optional<AudioFrame>(std::move(frame));
    };
    SessionConfig config;
    config.audio = lane("audio", std::move(source), std::make_unique<Sink<AudioFrame>>());
    config.audio->nodes.push_back(std::move(node));
    auto session = make_session(std::move(config));
    start(*session);
    auto report = finish(*session);
    CHECK(report->outcome == SessionOutcome::failed);
    CHECK(report->first_error && report->first_error->code == ErrorCode::processor_failed);
    CHECK(!report->first_error->detail.empty());
    CHECK(session->stats()[0].writes_accepted == 0);
  }

  auto drop_source = std::make_unique<Source<AudioFrame>>();
  auto drop_sink = std::make_unique<Sink<AudioFrame>>();
  drop_source->reading = [sent = false](Operation) mutable -> ReadResult<AudioFrame> {
    if (std::exchange(sent, true)) {
      return EndOfStream{};
    }
    return audio_frame(0);
  };
  drop_sink->writing = [](AudioFrame, Operation) -> Status { std::abort(); };
  auto drop_node = std::make_unique<Node<AudioFrame>>();
  drop_node->action = [](AudioFrame, Operation) -> Result<std::optional<AudioFrame>> {
    return std::optional<AudioFrame>{};
  };
  SessionConfig drop_config;
  drop_config.audio = lane("audio", std::move(drop_source), std::move(drop_sink));
  drop_config.audio->nodes.push_back(std::move(drop_node));
  auto dropped = make_session(std::move(drop_config));
  start(*dropped);
  CHECK(finish(*dropped)->outcome == SessionOutcome::eos);
  CHECK(dropped->stats()[0].processor_dropped == 1);
}

void lane_drain() {
  Event audio_drained;
  Event video_pending;
  Event video_sealed;
  std::atomic<int> audio_drains = 0;
  std::atomic<int> video_drains = 0;
  std::atomic<int> closes = 0;
  auto audio_in = std::make_unique<Source<AudioFrame>>();
  auto audio_out = std::make_unique<Sink<AudioFrame>>();
  auto video_in = std::make_unique<Source<VideoFrame>>();
  auto video_out = std::make_unique<Sink<VideoFrame>>();
  audio_out->draining = [&](Operation) -> Status {
    ++audio_drains;
    audio_drained.signal();
    return {};
  };
  video_in->reading = [&, i = 0](Operation op) mutable -> ReadResult<VideoFrame> {
    if (i == 2) {
      return EndOfStream{};
    }
    if (i == 1) {
      video_pending.signal();
      CHECK(video_sealed.wait(op.stop));
    }
    return video_frame(i++);
  };
  video_in->sealing = [&] { video_sealed.signal(); };
  video_out->draining = [&](Operation) -> Status { ++video_drains; return {}; };
  audio_in->closing = audio_out->closing = video_in->closing = video_out->closing =
      [&](Operation) -> Status { ++closes; return {}; };
  SessionConfig config;
  config.audio = lane("audio", std::move(audio_in), std::move(audio_out));
  config.video = lane("video", std::move(video_in), std::move(video_out));
  auto session = make_session(std::move(config));
  start(*session);
  audio_drained.wait();
  video_pending.wait();
  CHECK(session->state() == SessionState::running);
  session->request_stop(StopMode::drain);
  video_sealed.wait();
  CHECK(finish(*session)->outcome == SessionOutcome::drained);
  CHECK(audio_drains == 1 && video_drains == 1 && closes == 4);
  CHECK(session->stats()[1].writes_accepted == 2);
}

void startup_rollback() {
  for (const std::string failure : {"video_sink", "video_source"}) {
    std::vector<std::string> opened;
    std::vector<std::string> closed;
    const auto bind = [&](auto& port, std::string name) {
      port.opening = [&, name](OpenContext) -> Status {
        opened.push_back(name);
        if (name == failure) {
          return Error{ErrorCode::adapter_failed, "injected partial open"};
        }
        return {};
      };
      port.closing = [&, name](Operation) -> Status { closed.push_back(name); return {}; };
    };
    auto audio_in = std::make_unique<Source<AudioFrame>>();
    auto audio_out = std::make_unique<Sink<AudioFrame>>();
    auto video_in = std::make_unique<Source<VideoFrame>>();
    auto video_out = std::make_unique<Sink<VideoFrame>>();
    bind(*audio_in, "audio_source");
    bind(*audio_out, "audio_sink");
    bind(*video_in, "video_source");
    bind(*video_out, "video_sink");
    audio_in->reading = [](Operation) -> ReadResult<AudioFrame> { std::abort(); };
    SessionConfig config;
    config.audio = lane("audio", std::move(audio_in), std::move(audio_out));
    config.video = lane("video", std::move(video_in), std::move(video_out));
    auto session = make_session(std::move(config));
    start(*session);
    auto report = finish(*session);
    CHECK(report->outcome == SessionOutcome::failed && report->first_error);
    CHECK(report->first_error->detail == "injected partial open");
    CHECK(opened.size() == (failure == "video_sink" ? 2 : 4));
    CHECK(opened.front() == "audio_sink" && opened.back() == failure);
    CHECK(std::equal(opened.rbegin(), opened.rend(), closed.begin(), closed.end()));
  }

  for (bool startup_timeout : {false, true}) {
    Event opening;
    Event blocked;
    std::atomic<int> closes = 0;
    auto source = std::make_unique<Source<AudioFrame>>();
    auto sink = std::make_unique<Sink<AudioFrame>>();
    sink->opening = [&](OpenContext ctx) -> Status {
      opening.signal();
      CHECK(!blocked.wait(ctx.operation.stop));
      CHECK(ctx.operation.stop.stop_requested());
      return aborted();
    };
    sink->closing = [&](Operation) -> Status { ++closes; return {}; };
    source->opening = [](OpenContext) -> Status { std::abort(); };
    SessionConfig config;
    if (startup_timeout) {
      config.start_timeout = 80ms;
    }
    config.audio = lane("audio", std::move(source), std::move(sink));
    auto session = make_session(std::move(config));
    start(*session);
    opening.wait();
    if (!startup_timeout) {
      session->request_stop(StopMode::drain);
    }
    auto report = finish(*session);
    CHECK(report->outcome == (startup_timeout ? SessionOutcome::failed : SessionOutcome::discarded));
    if (startup_timeout) {
      CHECK(report->first_error->code == ErrorCode::deadline_exceeded);
    }
    CHECK(closes == 1);
  }
}

void source_fault_while_writing() {
  Event write_entered;
  Event video_entered;
  Event blocked;
  std::weak_ptr<PortEvents> events;
  auto audio_in = std::make_unique<Source<AudioFrame>>();
  auto audio_out = std::make_unique<Sink<AudioFrame>>();
  auto video_in = std::make_unique<Source<VideoFrame>>();
  auto video_out = std::make_unique<Sink<VideoFrame>>();
  audio_in->opening = [&](OpenContext ctx) -> Status { events = ctx.events; return {}; };
  audio_in->reading = [](Operation) -> ReadResult<AudioFrame> { return audio_frame(0); };
  audio_out->writing = [&](AudioFrame, Operation op) -> Status {
    write_entered.signal();
    CHECK(!blocked.wait(op.stop));
    CHECK(op.stop.stop_requested());
    return aborted();
  };
  video_in->reading = [&](Operation op) -> ReadResult<VideoFrame> {
    video_entered.signal();
    CHECK(!blocked.wait(op.stop));
    CHECK(op.stop.stop_requested());
    return aborted();
  };
  SessionConfig config;
  config.audio = lane("audio", std::move(audio_in), std::move(audio_out));
  config.video = lane("video", std::move(video_in), std::move(video_out));
  auto session = make_session(std::move(config));
  start(*session);
  write_entered.wait();
  video_entered.wait();
  auto callback = events.lock();
  CHECK(callback != nullptr);
  callback->report_failure({ErrorCode::adapter_failed, "source fault"});
  callback->report_failure({ErrorCode::adapter_failed, "later fault"});
  auto report = finish(*session);
  CHECK(report->outcome == SessionOutcome::failed && report->first_error->detail == "source fault");
  CHECK(session->stats()[0].writes_accepted == 0);
}

void discard_during_drain() {
  Event write_entered;
  Event process_entered;
  Event processor_release;
  Event sink_interrupted;
  Event sealed;
  Event blocked;
  std::atomic<bool> write_exited = false;
  std::atomic<bool> sink_discarded = false;
  auto audio_in = std::make_unique<Source<AudioFrame>>();
  auto audio_out = std::make_unique<Sink<AudioFrame>>();
  auto video_in = std::make_unique<Source<VideoFrame>>();
  auto video_out = std::make_unique<Sink<VideoFrame>>();
  audio_in->reading = [](Operation) -> ReadResult<AudioFrame> { return audio_frame(0); };
  audio_in->sealing = [&] { sealed.signal(); };
  audio_out->interrupting = [&] { sink_interrupted.signal(); };
  audio_out->writing = [&](AudioFrame, Operation op) -> Status {
    write_entered.signal();
    CHECK(!blocked.wait(op.stop));
    CHECK(op.stop.stop_requested());
    write_exited = true;
    return aborted();
  };
  audio_out->discarding = [&](Operation) -> Result<NativeTail> {
    CHECK(write_exited && !sink_discarded.exchange(true));
    return NativeTail::cleared;
  };
  audio_out->closing = [&](Operation) -> Status {
    CHECK(sink_discarded);
    return {};
  };
  video_in->reading = [](Operation) -> ReadResult<VideoFrame> { return video_frame(0); };
  video_out->writing = [](VideoFrame, Operation) -> Status { std::abort(); };
  auto node = std::make_unique<Node<VideoFrame>>();
  node->action = [&](VideoFrame frame, Operation) -> Result<std::optional<VideoFrame>> {
    process_entered.signal();
    processor_release.wait();
    return std::optional<VideoFrame>(std::move(frame));
  };
  SessionConfig config;
  config.audio = lane("audio", std::move(audio_in), std::move(audio_out));
  config.video = lane("video", std::move(video_in), std::move(video_out));
  config.video->nodes.push_back(std::move(node));
  auto session = make_session(std::move(config));
  start(*session);
  write_entered.wait();
  process_entered.wait();
  session->request_stop(StopMode::drain);
  sealed.wait();
  std::shared_ptr<const SessionReport> first;
  std::shared_ptr<const SessionReport> second;
  std::jthread one([&] { session->request_stop(StopMode::discard); first = finish(*session); });
  std::jthread two([&] { session->request_stop(StopMode::discard); second = finish(*session); });
  sink_interrupted.wait();
  processor_release.signal();
  one.join();
  two.join();
  CHECK(first == second && first->outcome == SessionOutcome::discarded);
  CHECK(!first->first_error && first->lanes[0].discarded_tail == NativeTail::cleared);
  const auto stats = session->stats();
  CHECK(stats[0].writes_accepted == 0 && stats[1].writes_accepted == 0);

  Event fault_write;
  Event fault_seal;
  auto fault_source = std::make_unique<Source<AudioFrame>>();
  auto fault_sink = std::make_unique<Sink<AudioFrame>>();
  fault_source->reading = [](Operation) -> ReadResult<AudioFrame> { return audio_frame(0); };
  fault_source->sealing = [&] { fault_seal.signal(); };
  fault_sink->writing = [&](AudioFrame, Operation) -> Status {
    fault_write.signal();
    fault_seal.wait();
    return aborted();
  };
  SessionConfig failure;
  failure.audio = lane("audio", std::move(fault_source), std::move(fault_sink));
  auto failed = make_session(std::move(failure));
  start(*failed);
  fault_write.wait();
  failed->request_stop(StopMode::drain);
  auto report = finish(*failed);
  CHECK(report->outcome == SessionOutcome::failed &&
        report->first_error->code == ErrorCode::operation_aborted);
}

void timeout_before_release() {
  Event read_entered;
  Event sealed;
  Event drain_entered;
  Event never;
  Event close_entered;
  Event release_callback;
  std::atomic<int> released = 0;
  auto source = std::make_unique<Source<AudioFrame>>();
  auto sink = std::make_unique<Sink<AudioFrame>>();
  source->reading = [&](Operation op) -> ReadResult<AudioFrame> {
    read_entered.signal();
    CHECK(sealed.wait(op.stop));
    return EndOfStream{};
  };
  source->sealing = [&] { sealed.signal(); };
  sink->draining = [&](Operation op) -> Status {
    drain_entered.signal();
    CHECK(!never.wait(op.stop));
    CHECK(op.stop.stop_requested());
    return aborted();
  };
  sink->closing = [&](Operation) -> Status {
    close_entered.signal();
    release_callback.wait();
    ++released;
    return {};
  };
  SessionConfig config;
  config.drain_timeout = 120ms;
  config.cleanup_timeout = 50ms;
  config.audio = lane("audio", std::move(source), std::move(sink));
  auto session = make_session(std::move(config));
  start(*session);
  read_entered.wait();
  session->request_stop(StopMode::drain);
  drain_entered.wait();
  close_entered.wait();
  CHECK(std::holds_alternative<WaitTimedOut>(session->wait_until(Clock::now() + 75ms)));
  CHECK(session->state() == SessionState::stopping && released == 0);
  release_callback.signal();
  auto report = finish(*session);
  CHECK(report->outcome == SessionOutcome::failed && released == 1);
  CHECK(report->first_error->code == ErrorCode::deadline_exceeded);
  CHECK(finish(*session) == report);
}

void destructor_and_prestart_stop() {
  auto source = std::make_unique<Source<AudioFrame>>();
  auto sink = std::make_unique<Sink<AudioFrame>>();
  source->opening = sink->opening = [](OpenContext) -> Status { std::abort(); };
  source->closing = sink->closing = [](Operation) -> Status { std::abort(); };
  SessionConfig config;
  config.audio = lane("audio", std::move(source), std::move(sink));
  auto session = make_session(std::move(config));
  session->request_stop(StopMode::drain);
  CHECK(finish(*session)->outcome == SessionOutcome::drained);
  CHECK(std::get<Error>(session->start()).code == ErrorCode::invalid_state);

  Event read_entered;
  Event never;
  std::atomic<int> closes = 0;
  auto active_source = std::make_unique<Source<AudioFrame>>();
  auto active_sink = std::make_unique<Sink<AudioFrame>>();
  active_source->reading = [&](Operation op) -> ReadResult<AudioFrame> {
    read_entered.signal();
    CHECK(!never.wait(op.stop));
    CHECK(op.stop.stop_requested());
    return aborted();
  };
  active_source->closing = active_sink->closing = [&](Operation) -> Status { ++closes; return {}; };
  SessionConfig active;
  active.audio = lane("audio", std::move(active_source), std::move(active_sink));
  auto running = make_session(std::move(active));
  start(*running);
  read_entered.wait();
  running.reset();
  CHECK(closes == 2);
}

void close_retry() {
  Event retry_arrived;
  Event allow_release;
  std::atomic<int> attempts = 0;
  std::atomic<int> released = 0;
  std::thread::id owner;
  auto source = std::make_unique<Source<AudioFrame>>();
  auto sink = std::make_unique<Sink<AudioFrame>>();
  sink->closing = [&](Operation) -> Status {
    if (++attempts == 1) {
      owner = std::this_thread::get_id();
      return Error{ErrorCode::adapter_failed, "close needs callback fence"};
    }
    CHECK(std::this_thread::get_id() == owner);
    retry_arrived.signal();
    allow_release.wait();
    ++released;
    return {};
  };
  SessionConfig config;
  config.audio = lane("audio", std::move(source), std::move(sink));
  auto session = make_session(std::move(config));
  start(*session);
  retry_arrived.wait();
  CHECK(std::holds_alternative<WaitTimedOut>(session->wait_until(Clock::now())));
  CHECK(session->state() == SessionState::stopping && released == 0);
  allow_release.signal();
  auto report = finish(*session);
  CHECK(report->outcome == SessionOutcome::failed && attempts == 2 && released == 1);
  CHECK(report->first_error->detail == "close needs callback fence");
}

}  // namespace

int main(int argc, char** argv) {
  const std::array tests{start_once, sample_outputs, lane_drain, startup_rollback,
                         source_fault_while_writing, discard_during_drain, timeout_before_release,
                         destructor_and_prestart_stop, close_retry};
  CHECK(argc == 2);
  const auto selected = std::strtoul(argv[1], nullptr, 10);
  CHECK(selected > 0 && selected <= tests.size());
  tests[selected - 1]();
}
