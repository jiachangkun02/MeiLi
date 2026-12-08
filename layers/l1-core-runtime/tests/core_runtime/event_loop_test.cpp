#include "event_loop_test_support.hpp"

#include <gtest/gtest.h>

#include <array>
#include <future>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace event_loop_tests {

TEST(event_loop, bounded_fifo) {
    constexpr int rounds = 8;
    constexpr int capacity = 3;
    EventLoop loop{capacity};
    struct Round {
        Signal entered, release, last;
    };
    std::array<Round, rounds> rounds_state;
    std::vector<int> observed;
    Signal finished;
    std::jthread runner([&] {
        EXPECT_TRUE(loop.run()) << "runner could not claim the FIFO loop";
        finished.set();
    });
    const auto owner = runner.get_id();

    for (int round = 0; round < rounds; ++round) {
        auto& gate = rounds_state[round];
        EXPECT_EQ(loop.post([&gate] {
            gate.entered.set();
            gate.release.wait("producer did not release the active FIFO task");
        }), PostResult::accepted) << "gate task rejected after previous batch";
        gate.entered.wait("FIFO runner did not take the gate task");

        // Order across producers is known: each post returns before the next starts.
        auto submit = [&](int slot) {
            const int id = round * capacity + slot;
            return loop.post([&, id, slot] {
                ASSERT_EQ(std::this_thread::get_id(), owner) << "FIFO callback ran on a producer";
                observed.push_back(id);
                if (slot == capacity - 1) gate.last.set();
            });
        };
        EXPECT_EQ(submit(0), PostResult::accepted) << "first pending task rejected";
        auto second = std::async(std::launch::async, [&] { return submit(1); });
        await(second, "cross-thread post waited for the active task");
        EXPECT_EQ(second.get(), PostResult::accepted) << "second producer rejected";
        EXPECT_EQ(submit(2), PostResult::accepted) << "running task counted against pending capacity";
        const auto overflow = loop.post([] { ADD_FAILURE() << "full queue ran the rejected task"; });
        EXPECT_EQ(overflow, PostResult::full);
        gate.release.set();
        gate.last.wait("batch tail did not execute");
    }
    loop.request_stop();
    finished.wait("FIFO runner did not finish");
    runner.join();
    ASSERT_EQ(observed.size(), rounds * capacity) << "accepted tasks lost or duplicated across wraps";
    for (int id = 0; id < rounds * capacity; ++id) {
        EXPECT_EQ(observed[id], id) << "cross-producer FIFO order changed at a ring wrap";
    }
}

TEST(event_loop, post_stop_race) {
    constexpr int writers = 3;
    constexpr int count = 32;
    constexpr int prefix = 4;
    EventLoop loop{writers * count};
    std::array<PostResult, writers * count> outcomes;
    outcomes.fill(PostResult::empty_task);
    std::vector<int> executed;
    std::array<Signal, writers> ready;
    Signal start_race, stopped, finished;

    std::jthread runner([&] {
        EXPECT_TRUE(loop.run()) << "runner did not claim the racing loop";
        finished.set();
    });
    const auto owner = runner.get_id();
    auto produce = [&](int writer) {
        for (int n = 0; n < count; ++n) {
            if (n == prefix) {
                ready[writer].set();
                start_race.wait("race start not signalled");
            }
            if (n == count - 1) stopped.wait("stop did not complete");
            const int id = writer * count + n;
            outcomes[id] = loop.post([&, id] {
                ASSERT_EQ(std::this_thread::get_id(), owner) << "racing post ran inline";
                executed.push_back(id);
            });
        }
    };
    std::array<std::future<void>, writers> producers;
    for (int i = 0; i < writers; ++i) producers[i] = std::async(std::launch::async, produce, i);
    for (auto& signal : ready) signal.wait("producer did not finish its prefix");
    start_race.set();
    loop.request_stop();
    stopped.set();
    for (auto& producer : producers) {
        await(producer, "producer failed to return after shutdown");
        producer.get();
    }
    finished.wait("accepted racing tasks did not drain");
    runner.join();

    std::array<int, writers * count> calls{};
    std::array<int, writers> last;
    last.fill(-1);
    for (int id : executed) {
        ASSERT_GE(id, 0);
        ASSERT_LT(id, writers * count);
        ++calls[id];
        const int writer = id / count;
        EXPECT_GT(id, last[writer]) << "racing producer's admitted order changed";
        last[writer] = id;
    }
    for (int id = 0; id < writers * count; ++id) {
        SCOPED_TRACE(id);
        const auto result = outcomes[id];
        EXPECT_TRUE(result == PostResult::accepted || result == PostResult::stopped)
            << "unexpected post result with room for every submission";
        if (id % count < prefix) {
            EXPECT_EQ(result, PostResult::accepted) << "pre-stop task rejected";
        }
        if (id % count == count - 1) {
            EXPECT_EQ(result, PostResult::stopped) << "late task admitted";
        }
        EXPECT_EQ(calls[id], result == PostResult::accepted ? 1 : 0)
            << "execution count disagrees with producer acknowledgement";
    }
}

TEST(event_loop, run_ownership) {
    EventLoop loop{2};
    Signal start, entered, loser_returned, release;
    std::array<Signal, 2> ready;
    std::array<std::thread::id, 2> ids;
    std::mutex trace_mutex;
    std::vector<std::pair<int, std::thread::id>> events;
    auto record = [&](int step) {
        std::lock_guard lock(trace_mutex);
        events.emplace_back(step, std::this_thread::get_id());
    };
    ASSERT_EQ(loop.post([&] {
        record(1);
        EXPECT_FALSE(loop.run()) << "recursive run claimed the dispatcher";
        EXPECT_EQ(loop.post([&] { record(4); }), PostResult::accepted) << "nested post rejected";
        entered.set();
        release.wait("in-flight callback not released");
        loop.request_stop();
        record(2);
    }), PostResult::accepted) << "outer callback rejected";
    ASSERT_EQ(loop.post([&] { record(3); }), PostResult::accepted) << "tail callback rejected";

    auto contend = [&](int i) {
        ids[i] = std::this_thread::get_id();
        ready[i].set();
        start.wait("runners did not start together");
        const bool claimed = loop.run();
        if (!claimed) loser_returned.set();
        return claimed;
    };
    std::array runners{std::async(std::launch::async, contend, 0),
                       std::async(std::launch::async, contend, 1)};
    for (auto& signal : ready) signal.wait("runner not ready");
    start.set();
    entered.wait("neither runner dispatched the callback");
    loser_returned.wait("second run blocked behind active callback");
    release.set();
    for (auto& result : runners) await(result, "runner did not finish");
    const bool first = runners[0].get();
    EXPECT_NE(runners[1].get(), first) << "run was not claimed exactly once";
    const auto owner = ids[first ? 0 : 1];
    EXPECT_EQ(events.size(), 4) << "wrong number of callback milestones";
    for (std::size_t i = 0; i < events.size(); ++i) {
        EXPECT_EQ(events[i].second, owner) << "callback ran outside the winning run thread";
        EXPECT_EQ(events[i].first, static_cast<int>(i + 1))
            << "nested post ran inline or jumped the FIFO tail";
    }
    auto restart = std::async(std::launch::async, [&] { return loop.run(); });
    await(restart, "repeat run blocked after draining");
    EXPECT_FALSE(restart.get()) << "loop restarted after draining";
}
}  // namespace event_loop_tests
