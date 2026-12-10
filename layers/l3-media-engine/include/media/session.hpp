#pragma once

#include "media/port.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace media {

enum class SessionState { created, starting, running, stopping, closed, failed };
enum class SessionOutcome { eos, drained, discarded, failed };

template <class F>
struct LaneSpec {
  std::string stream_id;
  std::string clock_id;
  std::unique_ptr<FrameSource<F>> source;
  std::vector<std::unique_ptr<Processor<F>>> nodes;
  std::unique_ptr<FrameSink<F>> sink;
};

struct SessionConfig {
  std::optional<LaneSpec<AudioFrame>> audio;
  std::optional<LaneSpec<VideoFrame>> video;
  std::chrono::milliseconds start_timeout{10'000};
  std::chrono::milliseconds drain_timeout{1'000};
  std::chrono::milliseconds cleanup_timeout{1'000};
};

struct LaneReport {
  std::string stream_id;
  std::optional<NativeTail> discarded_tail;
};

struct SessionReport {
  SessionOutcome outcome;
  std::optional<Error> first_error;
  std::vector<LaneReport> lanes;
};

struct LaneStats {
  std::string stream_id;
  std::uint64_t frames_read = 0;
  std::uint64_t processor_dropped = 0;
  std::uint64_t writes_accepted = 0;
};

using SessionStats = std::vector<LaneStats>;
struct WaitTimedOut {};
using WaitResult = std::variant<WaitTimedOut, std::shared_ptr<const SessionReport>>;

class Session {
 public:
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  [[nodiscard]] Status start();
  void request_stop(StopMode mode) noexcept;
  [[nodiscard]] WaitResult wait_until(Deadline deadline) const;
  [[nodiscard]] SessionState state() const;
  [[nodiscard]] SessionStats stats() const;
  ~Session();

  [[nodiscard]] static Result<std::unique_ptr<Session>> create(SessionConfig config);

 private:
  struct Impl;
  explicit Session(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace media
