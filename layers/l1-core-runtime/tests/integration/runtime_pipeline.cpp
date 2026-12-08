#include "core_runtime/buffer_pool.hpp"
#include "core_runtime/ipc_channel.hpp"
#include "core_runtime/loop_thread.hpp"

#include "../ipc/ipc_test_process.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <sys/wait.h>
#include <thread>
#include <vector>

namespace {
using namespace meili::runtime;

TEST(runtime_pipeline, worker_exchanges_leased_bytes_with_child_and_returns_slot) {
    auto [parent, child] = IpcChannel::make_pair();
    ipc_test::Child process{child.native_handle()};
    child.close();
    // Even a fatal assertion in this scope releases the endpoint and reaps the child below.
    [&] {
        const std::array input{std::byte{0}, std::byte{0xff}, std::byte{0x80}, std::byte{3}};
        BufferPool pool{input.size(), 1};
        auto lease = pool.try_acquire();
        ASSERT_TRUE(lease.has_value());
        std::copy(input.begin(), input.end(), lease->bytes().begin());
        EXPECT_FALSE(pool.try_acquire().has_value());
        std::optional<std::vector<std::byte>> response;
        const auto caller = std::this_thread::get_id();
        LoopThread worker{1};
        EXPECT_EQ(worker.post([&] {
            ASSERT_NE(std::this_thread::get_id(), caller);
            ASSERT_TRUE(parent.send(lease->bytes()));
            lease.reset();
            response = parent.receive();
        }), PostResult::accepted);
        worker.request_stop();
        ASSERT_NO_THROW(worker.join());
        ASSERT_TRUE(response.has_value());
        EXPECT_EQ(*response, (std::vector<std::byte>{input.rbegin(), input.rend()}));
        EXPECT_TRUE(pool.try_acquire().has_value());
    }();
    parent.close();
    const int status = process.wait();
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

} // namespace
