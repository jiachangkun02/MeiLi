#include "core_runtime/event_loop.hpp"

#include <rigtorp/SPSCQueue.h>

#include <condition_variable>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace meili::runtime {

using PendingTask = std::unique_ptr<std::function<void()>>;

struct EventLoop::Impl {
    explicit Impl(std::size_t capacity) : limit(capacity), pending(capacity) {}

    const std::size_t limit;
    std::mutex mutex;
    std::condition_variable ready;
    bool run_claimed = false;
    bool stopping = false;
    // Multiple posting threads share one producer role under mutex. Transfer
    // pointers so moving or destroying a user-defined capture happens outside it.
    rigtorp::SPSCQueue<PendingTask> pending;
};

EventLoop::EventLoop(std::size_t capacity) {
    if (capacity == 0) {
        throw std::invalid_argument("event loop capacity must be positive");
    }
    impl_ = std::make_unique<Impl>(capacity);
}

EventLoop::~EventLoop() {
    // The owner has finished all concurrent calls. If run() was never called,
    // release queued captures while reentrant post/run can still observe closure.
    impl_->stopping = true;
    impl_->run_claimed = true;
    PendingTask abandoned;
    while (impl_->pending.try_pop(abandoned)) {
        abandoned.reset();
    }
}

PostResult EventLoop::post(std::function<void()> task) {
    if (!task) {
        return PostResult::empty_task;
    }
    auto pending_task = std::make_unique<std::function<void()>>(std::move(task));
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->stopping) {
            return PostResult::stopped;
        }
        if (impl_->pending.size() >= impl_->limit || !impl_->pending.try_push(std::move(pending_task))) {
            return PostResult::full;
        }
    }
    impl_->ready.notify_one();
    return PostResult::accepted;
}

bool EventLoop::run() {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->run_claimed) {
            return false;
        }
        impl_->run_claimed = true;
    }

    std::exception_ptr first_failure;
    for (;;) {
        PendingTask task;
        {
            std::unique_lock lock(impl_->mutex);
            impl_->ready.wait(lock, [&] { return impl_->stopping || !impl_->pending.empty(); });
            if (!impl_->pending.try_pop(task)) {
                break;  // Admission is closed and the queue has drained.
            }
        }
        try {
            (*task)();
        } catch (...) {
            if (!first_failure) {
                first_failure = std::current_exception();
                request_stop();
            }
        }
    }
    if (first_failure) {
        std::rethrow_exception(first_failure);
    }
    return true;
}

void EventLoop::request_stop() noexcept {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->ready.notify_one();
}

}  // namespace meili::runtime
