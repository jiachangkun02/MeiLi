#pragma once

#include <cstddef>
#include <functional>
#include <memory>

namespace meili::runtime {

enum class PostResult { accepted, full, stopped, empty_task };

// A single-use, caller-run event loop. Join the runner and finish all calls
// before destroying the loop. Destroying a never-run loop releases pending tasks
// without invoking them. Tasks may post or request a stop from the runner.
class EventLoop {
public:
    // Capacity bounds pending callbacks. A callback being executed has left the queue.
    explicit EventLoop(std::size_t capacity);
    ~EventLoop();
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    // Thread-safe; never waits for space or invokes the callback inline.
    [[nodiscard]] PostResult post(std::function<void()> task);

    // Execute accepted tasks in FIFO order on this thread, including those
    // posted before run(). Returns false if another call already claimed the loop.
    // If a task throws, close admission, drain, then rethrow the first exception.
    [[nodiscard]] bool run();

    // Close admission and wake the runner. Already accepted tasks still execute.
    void request_stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace meili::runtime
