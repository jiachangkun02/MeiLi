#pragma once

#include "core_runtime/event_loop.hpp"

#include <memory>
#include <mutex>
#include <thread>

namespace meili::runtime {

// Owns a single EventLoop and starts its dedicated worker during construction.
class LoopThread {
public:
    explicit LoopThread(std::size_t capacity);
    ~LoopThread();
    LoopThread(const LoopThread&) = delete;
    LoopThread& operator=(const LoopThread&) = delete;

    [[nodiscard]] PostResult post(std::function<void()> task);
    void request_stop() noexcept;

    // Wait for exit and rethrow the first task failure to every joining caller.
    // A callback on this worker receives std::logic_error if it tries to join itself.
    void join();

private:
    struct State;
    std::shared_ptr<State> state_;
    std::once_flag joined_;
    std::thread worker_;
};

}  // namespace meili::runtime
