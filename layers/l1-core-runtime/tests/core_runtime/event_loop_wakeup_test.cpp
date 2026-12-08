#include "event_loop_test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>

namespace event_loop_tests {

TEST(event_loop, idle_wakeup) {
    using namespace std::chrono_literals;
    EventLoop loop{1};
    Signal first_dispatched;
    ASSERT_EQ(loop.post([&] { first_dispatched.set(); }), PostResult::accepted);
    auto runner = std::async(std::launch::async, [&] {
        EXPECT_TRUE(loop.run());
        return std::this_thread::get_id();
    });
    first_dispatched.wait("runner did not dispatch the initial marker");

    // The public API exposes completion, not the instant the worker parks.
    // Require delivery before stop so a missing post notification cannot borrow
    // the stop notification.
    EXPECT_EQ(runner.wait_for(25ms), std::future_status::timeout);
    std::promise<std::thread::id> delivered;
    auto delivery = delivered.get_future();
    const auto result = loop.post([&] { delivered.set_value(std::this_thread::get_id()); });
    EXPECT_EQ(result, PostResult::accepted);
    std::thread::id executor;
    if (result == PostResult::accepted) {
        await(delivery, "posting alone did not wake the idle runner");
        executor = delivery.get();
        EXPECT_NE(executor, std::this_thread::get_id());
        EXPECT_EQ(runner.wait_for(25ms), std::future_status::timeout);
    }
    loop.request_stop();
    await(runner, "stop alone did not wake the empty loop");
    const auto owner = runner.get();
    if (result == PostResult::accepted) {
        EXPECT_EQ(owner, executor) << "task executed outside the thread that called run()";
    }
}

TEST(event_loop, prestart_stop) {
    EXPECT_THROW(EventLoop{0}, std::invalid_argument);

    // VideoSDK's native example runs the loop on main and requests stop on a
    // control thread. Its header also promises that a pre-run stop is remembered.
    EventLoop loop{2};
    EventLoop independent{1};
    const auto main_thread = std::this_thread::get_id();
    std::vector<int> order;
    std::atomic<int> rejected_calls{0};
    auto rejected = [&] { ++rejected_calls; };
    Signal stop_returned;
    Signal runs_finished;
    auto controller = std::async(std::launch::async, [&] {
        for (const int id : {1, 2}) {
            const auto result = loop.post([&, id] {
                ASSERT_EQ(std::this_thread::get_id(), main_thread) << "pre-run post executed off main";
                order.push_back(id);
            });
            EXPECT_EQ(result, PostResult::accepted);
        }
        EXPECT_EQ(loop.post({}), PostResult::empty_task);
        EXPECT_EQ(loop.post(rejected), PostResult::full);
        loop.request_stop();
        loop.request_stop();
        EXPECT_EQ(loop.post({}), PostResult::empty_task);
        EXPECT_EQ(loop.post(rejected), PostResult::stopped);
        stop_returned.set();
        runs_finished.wait("main-thread run() did not return after stopping and draining");
    });

    stop_returned.wait("controller could not stop the loop before run()");
    EXPECT_TRUE(order.empty());
    EXPECT_TRUE(loop.run());
    EXPECT_EQ(order, (std::vector<int>{1, 2}));
    // As in vsaiortc's test_audio_stop_source, verify buffered delivery first
    // and observe the terminal result repeatedly at the public boundary.
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(loop.post(rejected), PostResult::stopped);
        EXPECT_FALSE(loop.run());
    }
    EXPECT_EQ(rejected_calls.load(), 0);

    int other_calls = 0;
    const auto independent_post = independent.post([&] { ++other_calls; independent.request_stop(); });
    EXPECT_EQ(independent_post, PostResult::accepted);
    if (independent_post == PostResult::accepted) {
        EXPECT_TRUE(independent.run());
        EXPECT_EQ(other_calls, 1);
    }
    runs_finished.set();
    await(controller, "controller failed to exit after drain");
    controller.get();
}

}  // namespace event_loop_tests
