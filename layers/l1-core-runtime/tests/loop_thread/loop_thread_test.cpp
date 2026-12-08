#include "core_runtime/loop_thread.hpp"
#include "../core_runtime/event_loop_test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using event_loop_tests::Signal;
using event_loop_tests::await;
using meili::runtime::LoopThread;
using meili::runtime::PostResult;
using namespace std::chrono_literals;

TEST(loop_thread, stops_admission_before_draining_on_one_worker) {
    Signal entered, release;
    std::vector<int> trace;
    std::thread::id executor;
    LoopThread worker{1};
    ASSERT_EQ(worker.post([&] {
        executor = std::this_thread::get_id();
        entered.set();
        release.wait("test did not release running callback");
        trace.push_back(1);
    }), PostResult::accepted);
    entered.wait("worker did not enter callback");
    EXPECT_NE(executor, std::this_thread::get_id());
    EXPECT_EQ(worker.post([&] {
        EXPECT_EQ(std::this_thread::get_id(), executor);
        trace.push_back(2);
    }), PostResult::accepted);
    EXPECT_EQ(worker.post([] { ADD_FAILURE() << "full queue executed rejected task"; }), PostResult::full);
    worker.request_stop();
    worker.request_stop();
    EXPECT_EQ(worker.post([] { ADD_FAILURE() << "stopped worker executed late task"; }), PostResult::stopped);
    EXPECT_EQ(worker.post({}), PostResult::empty_task);
    release.set();
    worker.join();
    EXPECT_EQ(trace, (std::vector<int>{1, 2}));
    EXPECT_THROW(LoopThread{0}, std::invalid_argument);
}

TEST(loop_thread, joiners_observe_first_failure_after_tail) {
    struct Failure {};
    Failure problem;
    Signal entered, release;
    std::atomic<int> tails{0};
    LoopThread worker{2};
    ASSERT_EQ(worker.post([&] {
        entered.set();
        release.wait("test did not release failing callback");
        throw &problem;
    }), PostResult::accepted);
    entered.wait("worker did not enter failing callback");
    EXPECT_EQ(worker.post([] { throw std::runtime_error("second failure"); }), PostResult::accepted);
    EXPECT_EQ(worker.post([&] {
        EXPECT_EQ(worker.post([] {}), PostResult::stopped);
        ++tails;
    }), PostResult::accepted);

    Signal first_ready, second_ready;
    auto observe = [&](Signal& ready) {
        ready.set();
        try {
            worker.join();
            ADD_FAILURE() << "join returned without the original task failure";
        } catch (Failure* error) {
            EXPECT_EQ(error, &problem);
        }
        EXPECT_EQ(tails.load(), 1);
    };
    auto first = std::async(std::launch::async, [&] { observe(first_ready); });
    auto second = std::async(std::launch::async, [&] { observe(second_ready); });
    first_ready.wait("first joiner did not start");
    second_ready.wait("second joiner did not start");
    EXPECT_EQ(first.wait_for(0s), std::future_status::timeout);
    EXPECT_EQ(second.wait_for(0s), std::future_status::timeout);
    release.set();
    await(first, "first joiner did not return");
    await(second, "second joiner did not return");
    first.get();
    second.get();
    EXPECT_THROW(worker.join(), Failure*);
}

// Arm once on a fresh worker. Thread-local destruction runs after its entry point
// has returned, so tests can distinguish callback completion from worker exit.
struct OnThreadExit {
    std::function<void()> notify;
    ~OnThreadExit() { notify(); }
};

TEST(loop_thread, callback_can_stop_and_recovers_from_self_join) {
    Signal entered, try_join, joining;
    LoopThread worker{1};
    ASSERT_EQ(worker.post([&] {
        entered.set();
        thread_local const OnThreadExit self_check{[&worker] {
            EXPECT_THROW(worker.join(), std::logic_error);
        }};
        try_join.wait("test did not allow self-join");
        EXPECT_THROW(worker.join(), std::logic_error);
        worker.request_stop();
    }), PostResult::accepted);
    entered.wait("worker did not enter self-join callback");
    auto observer = std::async(std::launch::async, [&] {
        joining.set();
        worker.join();
    });
    joining.wait("control thread did not start join");
    try_join.set();
    await(observer, "external join and self-join deadlocked");
    observer.get();
    worker.join();
}

TEST(loop_thread, owner_destruction_drains_and_waits_for_thread_exit) {
    struct Probe {
        Signal in_cleanup, release;
        std::atomic<int> delivered{0};
        std::atomic<bool> cleanup_finished{false};
    };
    auto probe = std::make_shared<Probe>();
    auto owner = std::async(std::launch::async, [probe] {
        {
            LoopThread worker{2};
            EXPECT_EQ(worker.post([probe] {
                thread_local const OnThreadExit on_exit{[probe] {
                    probe->in_cleanup.set();
                    probe->release.wait("test did not release thread-local cleanup");
                    probe->cleanup_finished.store(true);
                }};
                ++probe->delivered;
            }), PostResult::accepted);
            EXPECT_EQ(worker.post([probe] { ++probe->delivered; throw 10; }), PostResult::accepted);
        }
        return probe->cleanup_finished.load();
    });
    probe->in_cleanup.wait("worker did not reach thread-local cleanup");
    EXPECT_EQ(probe->delivered.load(), 2);
    EXPECT_EQ(owner.wait_for(25ms), std::future_status::timeout);
    probe->release.set();
    await(owner, "owner destructor failed to join the worker");
    EXPECT_TRUE(owner.get()) << "owner destructor returned before thread-local cleanup finished";
}

TEST(loop_thread, exiting_worker_can_create_and_join_another_worker) {
    Signal entered, release;
    auto completed = std::make_shared<std::promise<bool>>();
    auto result = completed->get_future();
    auto worker = std::make_shared<LoopThread>(1);
    ASSERT_EQ(worker->post([owner = worker, completed, &entered, &release]() mutable {
        // Execute after the detached worker entry returns, when its original state
        // can already be gone. The replacement must still accept an external join.
        thread_local const OnThreadExit on_exit{[completed] {
            try {
                LoopThread replacement{1};
                auto ran = std::make_shared<std::atomic<bool>>(false);
                const auto post = replacement.post([ran] { ran->store(true); });
                replacement.request_stop();
                replacement.join();
                completed->set_value(post == PostResult::accepted && ran->load());
            } catch (...) {
                completed->set_exception(std::current_exception());
            }
        }};
        entered.set();
        release.wait("test did not transfer sole ownership to the worker");
        owner.reset();
    }), PostResult::accepted);
    entered.wait("worker did not arm its thread-exit cleanup");
    worker.reset();
    release.set();
    await(result, "thread-exit cleanup failed to join the replacement worker");
    EXPECT_TRUE(result.get());
}

TEST(loop_thread, callback_releases_last_owner_and_drains_tail) {
    struct Probe {
        Signal entered, release, exiting;
        std::atomic<int> delivered{0};
    };
    auto probe = std::make_shared<Probe>();
    auto worker = std::make_shared<LoopThread>(1);
    std::weak_ptr<LoopThread> lifetime = worker;
    ASSERT_EQ(worker->post([held = worker, probe]() mutable {
        probe->entered.set();
        probe->release.wait("test did not transfer last owner to callback");
        held.reset();
    }), PostResult::accepted);
    probe->entered.wait("worker did not enter release callback");
    EXPECT_EQ(worker->post([probe] {
        ++probe->delivered;
        // The notifier owns the probe through completion of set(), including
        // when the test thread wakes before the TLS destructor returns.
        thread_local const OnThreadExit on_exit{[probe] { probe->exiting.set(); }};
    }), PostResult::accepted);
    worker.reset();
    probe->release.set();
    probe->exiting.wait("self-release did not drain and reach thread exit");
    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(probe->delivered.load(), 1);
}

}  // namespace
