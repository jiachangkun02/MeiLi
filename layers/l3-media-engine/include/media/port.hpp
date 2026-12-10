#pragma once

#include "media/frame.hpp"

namespace media {

template <class F>
class FrameSource {
 public:
  virtual ~FrameSource() = default;
  [[nodiscard]] virtual Status open(OpenContext context) = 0;
  [[nodiscard]] virtual ReadResult<F> read(Operation op) = 0;
  virtual void seal() noexcept = 0;
  virtual void interrupt() noexcept = 0;
  [[nodiscard]] virtual Status close(Operation op) = 0;
};

template <class F>
class Processor {
 public:
  virtual ~Processor() = default;
  [[nodiscard]] virtual Result<std::optional<F>> process(F frame, Operation op) = 0;
};

template <class F>
class FrameSink {
 public:
  virtual ~FrameSink() = default;
  [[nodiscard]] virtual Status open(OpenContext context) = 0;
  [[nodiscard]] virtual Status write(F frame, Operation op) = 0;
  [[nodiscard]] virtual Status drain(Operation op) = 0;
  virtual void interrupt() noexcept = 0;
  [[nodiscard]] virtual Result<NativeTail> discard(Operation op) = 0;
  [[nodiscard]] virtual Status close(Operation op) = 0;
};

}  // namespace media
