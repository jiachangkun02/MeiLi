#pragma once

#include <chrono>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace media {

using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
using Microseconds = std::chrono::microseconds;

enum class ErrorCode {
  invalid_config, invalid_frame, unsupported_format, invalid_state,
  capacity_exceeded, operation_aborted, deadline_exceeded,
  adapter_failed, processor_failed, no_output,
};

// Stable diagnostic names. Callers branch on the code and display the detail.
[[nodiscard]] constexpr std::string_view error_code_name(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::invalid_config: return "invalid_config";
    case ErrorCode::invalid_frame: return "invalid_frame";
    case ErrorCode::unsupported_format: return "unsupported_format";
    case ErrorCode::invalid_state: return "invalid_state";
    case ErrorCode::capacity_exceeded: return "capacity_exceeded";
    case ErrorCode::operation_aborted: return "operation_aborted";
    case ErrorCode::deadline_exceeded: return "deadline_exceeded";
    case ErrorCode::adapter_failed: return "adapter_failed";
    case ErrorCode::processor_failed: return "processor_failed";
    case ErrorCode::no_output: return "no_output";
  }
  return "unknown";
}

struct Error {
  ErrorCode code;
  std::string detail;
};

template <class T> using Result = std::variant<T, Error>;
using Status = Result<std::monostate>;

[[nodiscard]] inline Status ok() noexcept { return std::monostate{}; }

struct EndOfStream {};
template <class F> using ReadResult = std::variant<F, EndOfStream, Error>;

enum class StopMode { drain, discard };
enum class NativeTail { cleared, unknown };

struct Operation {
  std::stop_token stop;
  Deadline deadline = Deadline::max();
};

class PortEvents {
 public:
  virtual ~PortEvents() = default;
  virtual void report_failure(Error error) noexcept = 0;
};

struct OpenContext {
  Operation operation;
  std::weak_ptr<PortEvents> events;
};

}  // namespace media
