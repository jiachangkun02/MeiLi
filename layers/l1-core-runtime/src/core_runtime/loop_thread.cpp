#include "core_runtime/loop_thread.hpp"

#include <atomic>
#include <cstdint>
#include <exception>
#include <limits>
#include <stdexcept>
#include <utility>

namespace meili::runtime {
namespace {

// Thread-local destructors can launch another worker after the original run state
// has been freed. Keep a trivial TLS tag whose value is never issued twice.
thread_local std::uint64_t current_worker = 0;

std::uint64_t issue_worker_id() {
    static std::atomic<std::uint64_t> last{0};
    auto id = last.load(std::memory_order_relaxed);
    do {
        if (id == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("loop thread identity space exhausted");
        }
    } while (!last.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
    return id + 1;
}

}  // namespace

struct LoopThread::State {
    explicit State(std::size_t capacity) : loop(capacity) {}

    EventLoop loop;
    std::exception_ptr failure;
    const std::uint64_t id = issue_worker_id();
};

LoopThread::LoopThread(std::size_t capacity)
    : state_(std::make_shared<State>(capacity)), worker_([state = state_] {
        current_worker = state->id;
        try {
            (void)state->loop.run();
        } catch (...) {
            state->failure = std::current_exception();
        }
    }) {}

LoopThread::~LoopThread() {
    request_stop();
    if (current_worker == state_->id) {
        // The worker owns state until it drains and exits, including when its
        // current callback releases the last owner of this public handle.
        worker_.detach();
    } else {
        std::call_once(joined_, [this] { worker_.join(); });
    }
}

PostResult LoopThread::post(std::function<void()> task) {
    return state_->loop.post(std::move(task));
}

void LoopThread::request_stop() noexcept {
    state_->loop.request_stop();
}

void LoopThread::join() {
    if (current_worker == state_->id) {
        throw std::logic_error("loop thread cannot join itself");
    }
    std::call_once(joined_, [this] { worker_.join(); });
    if (state_->failure) {
        std::rethrow_exception(state_->failure);
    }
}

}  // namespace meili::runtime
