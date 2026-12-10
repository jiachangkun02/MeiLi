#include "media/session.hpp"

#include <folly/logging/xlog.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

XLOG_SET_CATEGORY_NAME("meili.media.session");

namespace media {
namespace {

using Milliseconds = std::chrono::milliseconds;

Deadline after(Deadline from, Milliseconds delay) {
  if (delay >= std::chrono::duration_cast<Milliseconds>(Deadline::max() - from)) {
    return Deadline::max();
  }
  return from + delay;
}

Error interrupted() {
  return {ErrorCode::operation_aborted, "session work interrupted"};
}

Error expired(const char* phase) {
  return {ErrorCode::deadline_exceeded, phase};
}

enum class Command { none, open_sink, open_source, run, discard, close_source, close_sink, exit };

bool is_media_work(Command command) {
  return command == Command::open_sink || command == Command::open_source ||
         command == Command::run;
}

struct Work {
  Command command = Command::none;
  Deadline deadline = Deadline::max();
};

struct Slot {
  std::jthread worker;
  Work work;
  bool busy = false;
  bool succeeded = false;
  Deadline finished_at{};
  std::optional<Deadline> lane_drain;
};

void log_finished(const SessionReport& report) noexcept {
  try {
    switch (report.outcome) {
      case SessionOutcome::eos:
        XLOG(INFO, "session finished outcome=eos");
        return;
      case SessionOutcome::drained:
        XLOG(INFO, "session finished outcome=drained");
        return;
      case SessionOutcome::discarded:
        XLOG(INFO, "session finished outcome=discarded");
        return;
      case SessionOutcome::failed:
        XLOG(ERR, "session finished outcome=failed error=", error_code_name(report.first_error->code));
        return;
    }
  } catch (...) {
    // Formatting or initializing diagnostics must preserve the published outcome.
  }
}

struct Control final : PortEvents {
  std::mutex mutex;
  std::condition_variable changed;
  SessionState state = SessionState::created;
  std::optional<StopMode> requested;
  std::optional<Deadline> first_drain_at;
  std::optional<Error> first_error;
  SessionStats stats;
  std::shared_ptr<SessionReport> report = std::make_shared<SessionReport>();
  bool aborting = false;
  bool retiring = false;
  bool reported = false;

  void report_failure(Error error) noexcept override {
    {
      const std::lock_guard lock(mutex);
      if (reported || first_error ||
          (error.code == ErrorCode::operation_aborted &&
           (aborting || requested == StopMode::discard))) {
        return;
      }
      first_error.emplace(std::move(error));
    }
    changed.notify_all();
  }

  void remember(Error error) {
    if (!first_error) {
      first_error.emplace(std::move(error));
    }
  }

  void finish(std::unique_lock<std::mutex> lock, SessionOutcome outcome) noexcept {
    report->outcome = first_error ? SessionOutcome::failed : outcome;
    report->first_error = std::move(first_error);
    state = report->outcome == SessionOutcome::failed ? SessionState::failed : SessionState::closed;
    reported = true;
    std::shared_ptr<const SessionReport> completed = report;
    lock.unlock();
    changed.notify_all();
    // Host log handlers may query the session, including its final report.
    log_finished(*completed);
  }
};

bool same_meta(const FrameMeta& left, const FrameMeta& right) {
  return left.sequence == right.sequence && left.pts == right.pts &&
         left.duration == right.duration && left.dropped_before == right.dropped_before;
}

std::pair<std::size_t, std::size_t> extent(const AudioFrame& frame) {
  return {frame.samples.size(), frame.channels};
}

std::pair<std::size_t, std::size_t> extent(const VideoFrame& frame) {
  return {frame.width, frame.height};
}

template <class F>
bool valid(const LaneSpec<F>& lane) {
  return !lane.stream_id.empty() && !lane.clock_id.empty() && lane.source && lane.sink &&
         std::ranges::all_of(lane.nodes, [](const auto& node) { return node != nullptr; });
}

}  // namespace

struct Session::Impl {
  using Lane = std::variant<LaneSpec<AudioFrame>, LaneSpec<VideoFrame>>;
  struct OpenAttempt {
    std::size_t lane;
    Command command;
  };

  explicit Impl(SessionConfig config)
      : start_timeout(config.start_timeout),
        drain_timeout(config.drain_timeout),
        cleanup_timeout(config.cleanup_timeout) {
    if (config.audio) {
      add_lane(std::move(*config.audio));
    }
    if (config.video) {
      add_lane(std::move(*config.video));
    }
  }

  template <class F>
  void add_lane(LaneSpec<F> lane) {
    control->stats.push_back(LaneStats{lane.stream_id});
    control->report->lanes.push_back(LaneReport{lane.stream_id, std::nullopt});
    lanes[count++] = std::move(lane);
  }

  std::optional<Deadline> discard_or_deadline_locked() const {
    if (control->aborting || control->requested == StopMode::discard || control->first_error) {
      return std::nullopt;
    }
    return control->first_drain_at ? after(*control->first_drain_at, drain_timeout)
                                   : Deadline::max();
  }

  std::optional<Operation> media_operation() const {
    const std::lock_guard lock(control->mutex);
    const auto limit = discard_or_deadline_locked();
    if (!limit) {
      return std::nullopt;
    }
    return Operation{abort_token.get_token(), *limit};
  }

  template <class F>
  Result<std::optional<F>> run_node(Processor<F>& node, F frame, Operation op) {
    try {
      return node.process(std::move(frame), op);
    } catch (const std::exception& error) {
      return Error{ErrorCode::processor_failed, error.what()};
    } catch (...) {
      return Error{ErrorCode::processor_failed, "processor threw an unknown exception"};
    }
  }

  template <class F>
  Status process_frame(std::size_t index, LaneSpec<F>& lane, F frame) {
    if (auto checked = validate_frame(frame); std::holds_alternative<Error>(checked)) {
      return checked;
    }
    {
      const std::lock_guard lock(control->mutex);
      ++control->stats[index].frames_read;
    }
    const auto metadata = frame.meta;
    const auto dimensions = extent(frame);
    for (auto& node : lane.nodes) {
      auto op = media_operation();
      if (!op) {
        return interrupted();
      }
      auto result = run_node(*node, std::move(frame), *op);
      if (auto* error = std::get_if<Error>(&result)) {
        return std::move(*error);
      }
      auto& output = std::get<std::optional<F>>(result);
      if (!output) {
        const std::lock_guard lock(control->mutex);
        ++control->stats[index].processor_dropped;
        return ok();
      }
      frame = std::move(*output);
      auto checked = validate_frame(frame);
      if (auto* error = std::get_if<Error>(&checked)) {
        return Error{ErrorCode::processor_failed, std::move(error->detail)};
      }
      if (!same_meta(metadata, frame.meta) || dimensions != extent(frame)) {
        return Error{ErrorCode::processor_failed, "processor changed timing or frame extent"};
      }
    }
    auto op = media_operation();
    if (!op) {
      return interrupted();
    }
    auto result = lane.sink->write(std::move(frame), *op);
    if (std::holds_alternative<std::monostate>(result)) {
      const std::lock_guard lock(control->mutex);
      ++control->stats[index].writes_accepted;
    }
    return result;
  }

  template <class F>
  Status drain_lane(std::size_t index, FrameSink<F>& sink) {
    Deadline deadline;
    {
      const std::lock_guard lock(control->mutex);
      const auto global = discard_or_deadline_locked();
      if (!global) {
        return interrupted();
      }
      deadline = std::min(*global, after(Clock::now(), drain_timeout));
      slots[index].lane_drain = deadline;
    }
    control->changed.notify_all();

    auto status = sink.drain({abort_token.get_token(), deadline});
    if (std::holds_alternative<std::monostate>(status) && Clock::now() >= deadline) {
      return expired("lane drain deadline exceeded");
    }
    return status;
  }

  template <class F>
  Status run_lane(std::size_t index, LaneSpec<F>& lane) {
    std::optional<Microseconds> last_pts;
    while (auto op = media_operation()) {
      auto next = lane.source->read(*op);
      if (auto* error = std::get_if<Error>(&next)) {
        return std::move(*error);
      }
      if (std::holds_alternative<EndOfStream>(next)) {
        return drain_lane(index, *lane.sink);
      }
      auto& frame = std::get<F>(next);
      if (frame.meta.pts) {
        if (last_pts && *frame.meta.pts < *last_pts) {
          return Error{ErrorCode::invalid_frame, "input PTS regressed"};
        }
        last_pts = frame.meta.pts;
      }
      auto status = process_frame(index, lane, std::move(frame));
      if (std::holds_alternative<Error>(status)) {
        return status;
      }
    }
    return interrupted();
  }

  Status execute(std::size_t index, Work work) {
    const auto op = Operation{is_media_work(work.command) ? abort_token.get_token()
                                                          : std::stop_token{},
                              work.deadline};
    return std::visit(
        [&](auto& lane) -> Status {
          switch (work.command) {
            case Command::open_sink:
              return lane.sink->open({op, control});
            case Command::open_source:
              return lane.source->open({op, control});
            case Command::run:
              return run_lane(index, lane);
            case Command::discard: {
              auto result = lane.sink->discard(op);
              if (auto* error = std::get_if<Error>(&result)) {
                return std::move(*error);
              }
              const std::lock_guard lock(control->mutex);
              control->report->lanes[index].discarded_tail = std::get<NativeTail>(result);
              return ok();
            }
            case Command::close_source:
              return lane.source->close(op);
            case Command::close_sink:
              return lane.sink->close(op);
            case Command::none:
            case Command::exit:
              return Error{ErrorCode::invalid_state, "unexpected lane command"};
          }
          return Error{ErrorCode::invalid_state, "unknown lane command"};
        },
        lanes[index]);
  }

  Status execute_guarded(std::size_t index, Work work) {
    try {
      return execute(index, work);
    } catch (const std::exception& error) {
      return Error{ErrorCode::adapter_failed, error.what()};
    } catch (...) {
      return Error{ErrorCode::adapter_failed, "port threw an unknown exception"};
    }
  }

  void work_loop(std::size_t index) {
    auto& slot = slots[index];
    for (;;) {
      Work work;
      {
        std::unique_lock lock(control->mutex);
        control->changed.wait(lock, [&] { return slot.work.command != Command::none; });
        work = std::exchange(slot.work, {});
      }
      if (work.command == Command::exit) {
        return;
      }
      auto status = execute_guarded(index, work);
      const auto finished = Clock::now();
      {
        const std::lock_guard lock(control->mutex);
        auto* error = std::get_if<Error>(&status);
        slot.succeeded = error == nullptr;
        slot.finished_at = finished;
        slot.busy = false;
        slot.lane_drain.reset();
        if (error && !(is_media_work(work.command) && error->code == ErrorCode::operation_aborted &&
                       (control->aborting || control->requested == StopMode::discard ||
                        control->first_error))) {
          control->remember(std::move(*error));
        }
      }
      control->changed.notify_all();
    }
  }

  void post_locked(std::size_t index, Command command, Deadline deadline = Deadline::max()) {
    auto& slot = slots[index];
    slot.busy = true;
    slot.work = {command, deadline};
    control->changed.notify_all();
  }

  bool try_open(std::size_t index, Command command, Deadline deadline) {
    std::unique_lock lock(control->mutex);
    if (control->requested || control->first_error) {
      return false;
    }
    if (Clock::now() >= deadline) {
      control->remember(expired("session startup deadline exceeded"));
      return false;
    }

    attempts[attempt_count++] = {index, command};
    post_locked(index, command, deadline);
    auto& slot = slots[index];
    control->changed.wait_until(lock, deadline, [&] {
      return !slot.busy || control->requested || control->first_error;
    });
    if (control->requested || control->first_error) {
      return false;
    }
    if (slot.busy || slot.finished_at >= deadline) {
      control->remember(expired("session startup deadline exceeded"));
      return false;
    }
    return slot.succeeded;
  }

  bool prepare(Deadline deadline) {
    try {
      for (std::size_t index = 0; index < count; ++index) {
        slots[index].worker = std::jthread([this, index] { work_loop(index); });
      }
    } catch (const std::exception& error) {
      control->report_failure({ErrorCode::adapter_failed, error.what()});
      return false;
    }
    for (auto command : {Command::open_sink, Command::open_source}) {
      for (std::size_t index = 0; index < count; ++index) {
        if (!try_open(index, command, deadline)) {
          return false;
        }
      }
    }
    const std::lock_guard lock(control->mutex);
    if (control->requested || control->first_error) {
      return false;
    }
    control->state = SessionState::running;
    started_processing = true;
    for (std::size_t index = 0; index < count; ++index) {
      post_locked(index, Command::run);
    }
    return true;
  }

  bool idle_locked() const {
    return std::none_of(slots.begin(), slots.begin() + count,
                        [](const Slot& slot) { return slot.busy; });
  }

  void seal_inputs() {
    for (std::size_t index = 0; index < count; ++index) {
      bool running;
      {
        const std::lock_guard lock(control->mutex);
        running = slots[index].busy;
      }
      if (running) {
        std::visit([](auto& lane) { lane.source->seal(); }, lanes[index]);
      }
    }
  }

  SessionOutcome monitor() {
    bool sealed = false;
    std::unique_lock lock(control->mutex);
    for (;;) {
      if (control->first_error || control->requested == StopMode::discard) {
        return SessionOutcome::discarded;
      }

      const auto global_deadline = control->first_drain_at
          ? after(*control->first_drain_at, drain_timeout)
          : Deadline::max();
      auto deadline = global_deadline;
      for (std::size_t index = 0; index < count; ++index) {
        deadline = std::min(deadline, slots[index].lane_drain.value_or(Deadline::max()));
      }

      if (idle_locked()) {
        for (std::size_t index = 0; index < count; ++index) {
          if (slots[index].finished_at >= global_deadline) {
            control->remember(expired("session drain deadline exceeded"));
            return SessionOutcome::discarded;
          }
        }
        control->state = SessionState::stopping;
        control->retiring = true;
        return control->first_drain_at ? SessionOutcome::drained : SessionOutcome::eos;
      }
      if (Clock::now() >= deadline) {
        control->remember(expired("session drain deadline exceeded"));
        return SessionOutcome::discarded;
      }
      if (control->requested == StopMode::drain && !sealed) {
        control->state = SessionState::stopping;
        sealed = true;
        lock.unlock();
        seal_inputs();
        lock.lock();
        continue;
      }
      control->changed.wait_until(lock, deadline);
    }
  }

  void interrupt_ports() {
    for (std::size_t i = 0; i < attempt_count; ++i) {
      const auto [index, command] = attempts[i];
      if (command == Command::open_sink) {
        std::visit([](auto& lane) { lane.sink->interrupt(); }, lanes[index]);
      } else {
        std::visit([](auto& lane) { lane.source->interrupt(); }, lanes[index]);
      }
    }
    abort_token.request_stop();
  }

  void await_idle(Deadline deadline) {
    std::unique_lock lock(control->mutex);
    if (!control->changed.wait_until(lock, deadline, [&] { return idle_locked(); })) {
      control->remember(expired("session cleanup deadline exceeded"));
      control->changed.wait(lock, [&] { return idle_locked(); });
    }
  }

  bool cleanup_command(OpenAttempt attempt, Command command, Deadline deadline) {
    {
      const std::lock_guard lock(control->mutex);
      const auto limit = Clock::now() < deadline ? deadline : Deadline::max();
      post_locked(attempt.lane, command, limit);
    }
    await_idle(deadline);
    const std::lock_guard lock(control->mutex);
    auto& slot = slots[attempt.lane];
    if (slot.finished_at >= deadline) {
      control->remember(expired("session cleanup deadline exceeded"));
    }
    return slot.succeeded;
  }

  void clean(SessionOutcome outcome) {
    const auto deadline = after(Clock::now(), cleanup_timeout);
    {
      const std::lock_guard lock(control->mutex);
      control->state = SessionState::stopping;
      control->retiring = true;
      control->aborting = outcome == SessionOutcome::discarded;
    }
    control->changed.notify_all();
    if (outcome == SessionOutcome::discarded) {
      interrupt_ports();
    }
    await_idle(deadline);
    if (outcome == SessionOutcome::discarded && started_processing) {
      for (std::size_t i = 0; i < attempt_count; ++i) {
        const auto attempt = attempts[i];
        if (attempt.command == Command::open_sink) {
          cleanup_command(attempt, Command::discard, deadline);
        }
      }
    }
    for (std::size_t i = attempt_count; i > 0; --i) {
      const auto attempt = attempts[i - 1];
      const auto command = attempt.command == Command::open_sink ? Command::close_sink
                                                                  : Command::close_source;
      while (!cleanup_command(attempt, command, deadline)) {
        // Failed close leaves ownership with the same worker. Pace retries if the
        // port immediately reports failure while its callbacks are still in flight.
        std::unique_lock lock(control->mutex);
        const auto retry_at = after(Clock::now(), Milliseconds{10});
        control->changed.wait_until(lock, retry_at, [] { return false; });
      }
    }
    for (std::size_t index = 0; index < count; ++index) {
      if (slots[index].worker.joinable()) {
        {
          const std::lock_guard lock(control->mutex);
          post_locked(index, Command::exit);
        }
        slots[index].worker.join();
      }
    }
    control->finish(std::unique_lock(control->mutex), outcome);
  }

  void supervise(Deadline start_deadline) {
    const auto outcome = prepare(start_deadline) ? monitor() : SessionOutcome::discarded;
    clean(outcome);
  }

  Milliseconds start_timeout;
  Milliseconds drain_timeout;
  Milliseconds cleanup_timeout;
  std::shared_ptr<Control> control = std::make_shared<Control>();
  std::array<Lane, 2> lanes;
  std::array<Slot, 2> slots;
  std::array<OpenAttempt, 4> attempts{};
  std::size_t count = 0;
  std::size_t attempt_count = 0;
  bool started_processing = false;
  std::stop_source abort_token;
  std::jthread supervisor;
};

Session::Session(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Result<std::unique_ptr<Session>> Session::create(SessionConfig config) {
  if ((!config.audio && !config.video) || (config.audio && !valid(*config.audio)) ||
      (config.video && !valid(*config.video)) ||
      (config.audio && config.video && config.audio->stream_id == config.video->stream_id) ||
      config.start_timeout <= Milliseconds::zero() || config.drain_timeout <= Milliseconds::zero() ||
      config.cleanup_timeout <= Milliseconds::zero()) {
    return Error{ErrorCode::invalid_config, "invalid session configuration"};
  }
  return std::unique_ptr<Session>(new Session(std::make_unique<Impl>(std::move(config))));
}

Status Session::start() {
  auto& control = *impl_->control;
  std::unique_lock lock(control.mutex);
  if (control.state == SessionState::starting || control.state == SessionState::running) {
    return ok();
  }
  if (control.state != SessionState::created) {
    return Error{ErrorCode::invalid_state, "session has already stopped"};
  }
  control.state = SessionState::starting;
  const auto deadline = after(Clock::now(), impl_->start_timeout);
  try {
    impl_->supervisor = std::jthread([impl = impl_.get(), deadline] { impl->supervise(deadline); });
  } catch (const std::exception& error) {
    Error failure{ErrorCode::adapter_failed, error.what()};
    control.remember(failure);
    control.finish(std::move(lock), SessionOutcome::failed);
    return failure;
  }
  return ok();
}

void Session::request_stop(StopMode mode) noexcept {
  auto& control = *impl_->control;
  {
    std::unique_lock lock(control.mutex);
    if (control.reported || control.retiring || control.requested == StopMode::discard ||
        control.requested == mode) {
      return;
    }
    control.requested = mode;
    if (mode == StopMode::drain) {
      control.first_drain_at = Clock::now();
    }
    if (control.state == SessionState::created) {
      control.finish(std::move(lock),
                     mode == StopMode::drain ? SessionOutcome::drained : SessionOutcome::discarded);
      return;
    }
  }
  control.changed.notify_all();
}

WaitResult Session::wait_until(Deadline deadline) const {
  auto& control = *impl_->control;
  std::unique_lock lock(control.mutex);
  if (!control.changed.wait_until(lock, deadline, [&] { return control.reported; })) {
    return WaitTimedOut{};
  }
  return std::shared_ptr<const SessionReport>(control.report);
}

SessionState Session::state() const {
  const std::lock_guard lock(impl_->control->mutex);
  return impl_->control->state;
}

SessionStats Session::stats() const {
  const std::lock_guard lock(impl_->control->mutex);
  return impl_->control->stats;
}

Session::~Session() {
  request_stop(StopMode::discard);
  if (impl_->supervisor.joinable()) {
    impl_->supervisor.join();
  }
}

}  // namespace media
