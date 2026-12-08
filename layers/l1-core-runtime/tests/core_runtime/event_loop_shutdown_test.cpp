#include "event_loop_test_support.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace event_loop_tests {

// LiveKit's ShutdownRejectsReinitializeAndDropsNewEventsWhileDraining gates an
// in-flight callback. Here request_stop() must return while run() is still gated.
TEST(event_loop, inflight_stop) {
    Signal entered;
    Signal release;
    std::mutex mutex;
    std::vector<char> trace;
    auto record = [&](char step) {
        std::lock_guard lock(mutex);
        trace.push_back(step);
    };
    EventLoop loop{4};
    ASSERT_EQ(loop.post([&] {
        record('A');
        entered.set();
        release.wait("in-flight callback was never released");
        record('a');
    }), PostResult::accepted);

    auto runner = std::async(std::launch::async, [&] { return loop.run(); });
    entered.wait("runner never entered initial callback");
    auto control = std::async(std::launch::async, [&] {
        const auto second = loop.post([&] { record('B'); });
        const auto third = loop.post([&] { record('C'); });
        loop.request_stop();
        loop.request_stop();
        const auto late = loop.post([&] { record('X'); });
        return std::array{second, third, late};
    });
    await(control, "post/stop blocked on the in-flight callback");
    const auto results = control.get();
    const auto while_held = runner.wait_for(std::chrono::seconds{0});
    std::vector<char> before_release;
    {
        std::lock_guard lock(mutex);
        before_release = trace;
    }
    release.set();
    await(runner, "run did not return after the stop and callback release");

    EXPECT_TRUE(runner.get());
    const std::array expected{PostResult::accepted, PostResult::accepted, PostResult::stopped};
    EXPECT_EQ(results, expected);
    EXPECT_EQ(while_held, std::future_status::timeout);
    EXPECT_EQ(before_release, std::vector<char>{'A'});
    EXPECT_EQ(trace, (std::vector<char>{'A', 'a', 'B', 'C'}))
        << "only accepted callbacks may run, once in admission order";
}

TEST(event_loop, task_failure) {
    int failure_identity = 0;
    std::vector<int> trace;
    PostResult after_failure = PostResult::accepted;
    EventLoop loop{4};
    ASSERT_EQ(loop.post([&] {
        trace.push_back(1);
        throw &failure_identity;  // Distinct from std::exception and from the later error.
    }), PostResult::accepted);
    ASSERT_EQ(loop.post([&] {
        trace.push_back(2);
        after_failure = loop.post([&] { trace.push_back(99); });
        throw std::runtime_error("second failure");
    }), PostResult::accepted);
    ASSERT_EQ(loop.post([&] { trace.push_back(3); }), PostResult::accepted);

    auto runner = std::async(std::launch::async, [&] { return loop.run(); });
    await(runner, "a task exception failed to stop the loop");
    try {
        (void)runner.get();
        ADD_FAILURE() << "run returned without rethrowing the first task exception";
    } catch (int* reported) {
        EXPECT_EQ(reported, &failure_identity);
    }
    EXPECT_EQ(after_failure, PostResult::stopped);
    EXPECT_EQ(trace, (std::vector<int>{1, 2, 3}));
    auto restart = std::async(std::launch::async, [&] { return loop.run(); });
    await(restart, "repeat run on the failed loop blocked");
    EXPECT_FALSE(restart.get());
}

TEST(event_loop, capture_lifetime) {
    auto scenario = std::async(std::launch::async, [] {
        int abandoned_runs = 0;
        PostResult on_abandon = PostResult::accepted;
        bool claimed_in_destructor = true;
        {
            EventLoop unrun{1};
            auto token = std::shared_ptr<void>(nullptr, [&](void*) {
                on_abandon = unrun.post([] {});
                claimed_in_destructor = unrun.run();
            });
            ASSERT_EQ(unrun.post([token = std::move(token), &abandoned_runs] { ++abandoned_runs; }),
                      PostResult::accepted);
        }
        EXPECT_FALSE(claimed_in_destructor);
        EXPECT_EQ(on_abandon, PostResult::stopped);
        EXPECT_EQ(abandoned_runs, 0);

        PostResult on_execute = PostResult::stopped;
        PostResult on_reject = PostResult::accepted;
        int rejected_runs = 0;
        int tail_runs = 0;
        EventLoop loop{1};
        auto accepted_token = std::shared_ptr<void>(nullptr, [&](void*) {
            on_execute = loop.post([&] { ++tail_runs; });
            loop.request_stop();
        });
        ASSERT_EQ(loop.post([token = std::move(accepted_token)] {}), PostResult::accepted);
        auto rejected_token = std::shared_ptr<void>(nullptr, [&](void*) { on_reject = loop.post([] {}); });
        const auto result = loop.post([token = std::move(rejected_token), &rejected_runs] { ++rejected_runs; });
        EXPECT_EQ(result, PostResult::full);
        EXPECT_EQ(on_reject, PostResult::full) << "last capture must be released before post() returns";
        EXPECT_TRUE(loop.run());
        EXPECT_EQ(on_execute, PostResult::accepted);
        EXPECT_EQ(tail_runs, 1);
        EXPECT_EQ(rejected_runs, 0);
    });
    await(scenario, "reentrant callable destruction blocked the loop");
    scenario.get();
}

}  // namespace event_loop_tests
