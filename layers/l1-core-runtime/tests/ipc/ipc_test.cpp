#include "core_runtime/ipc_channel.hpp"
#include "ipc_test_process.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <future>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <sys/socket.h>
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>


namespace {
using meili::runtime::IpcChannel;
using Packet = std::vector<std::byte>;

static_assert(!std::is_copy_constructible_v<IpcChannel>);
static_assert(std::is_nothrow_move_constructible_v<IpcChannel>);

TEST(ipc, spawned_process_exchanges_distinct_ordered_packets) {
    auto [parent, peer] = IpcChannel::make_pair();
    for (int fd : {parent.native_handle(), peer.native_handle()}) {
        const int flags = ::fcntl(fd, F_GETFD);
        ASSERT_GE(flags, 0);
        EXPECT_NE(flags & FD_CLOEXEC, 0);
    }

    ipc_test::Child process{peer.native_handle()};
    peer.close();

    const std::array packets{Packet{std::byte{0x80}, std::byte{0}, std::byte{0xff}}, Packet{},
                             Packet{std::byte{1}}, Packet{std::byte{0}, std::byte{4}}};
    for (const auto& packet : packets) EXPECT_TRUE(parent.send(packet));
    for (auto expected : packets) {
        std::reverse(expected.begin(), expected.end());
        EXPECT_EQ(parent.receive(), expected);
    }

    parent.close();
    const int status = process.wait();
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(ipc, payload_limit_preserves_next_packet) {
    auto [writer, reader] = IpcChannel::make_pair();
    Packet payload(IpcChannel::max_payload_size + 1, std::byte{0x5a});
    EXPECT_THROW((void)writer.send(payload), std::length_error);
    payload.pop_back();
    payload.front() = std::byte{1};
    payload.back() = std::byte{2};
    ASSERT_TRUE(writer.send(payload));
    writer.close();
    EXPECT_EQ(reader.receive(), payload);
    EXPECT_FALSE(reader.receive());
    EXPECT_FALSE(reader.receive());
    EXPECT_FALSE(reader.send({}));
}

TEST(ipc, move_assignment_releases_previous_endpoint) {
    auto [first, reader] = IpcChannel::make_pair();
    auto [replacement, old_peer] = IpcChannel::make_pair();
    replacement = std::move(first);
    EXPECT_FALSE(old_peer.receive());
    EXPECT_EQ(first.native_handle(), -1);
    EXPECT_FALSE(first.send({}));
    first.close();
    IpcChannel moved{std::move(replacement)};
    EXPECT_EQ(replacement.native_handle(), -1);
    ASSERT_TRUE(moved.send({}));
    moved.close();
    moved.close();
    EXPECT_EQ(reader.receive(), Packet{});
    EXPECT_FALSE(reader.receive());
}

TEST(ipc, inherited_descriptor_ownership_and_close_on_exec) {
    auto [left, right] = IpcChannel::make_pair();
    const int duplicate = ::dup(left.native_handle());
    ASSERT_GE(duplicate, 0);
    {
        auto inherited = IpcChannel::adopt(duplicate);
        ASSERT_EQ(inherited.native_handle(), duplicate);
        const int flags = ::fcntl(duplicate, F_GETFD);
        ASSERT_GE(flags, 0);
        EXPECT_NE(flags & FD_CLOEXEC, 0);
        left.close();
        ASSERT_TRUE(inherited.send({}));
    }
    EXPECT_EQ(right.receive(), Packet{});
    EXPECT_FALSE(right.receive());
    int pipe_fds[2];
    ASSERT_EQ(::pipe(pipe_fds), 0);
    EXPECT_THROW((void)IpcChannel::adopt(pipe_fds[0]), std::system_error);
    EXPECT_EQ(::fcntl(pipe_fds[0], F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    ::close(pipe_fds[1]);
}

TEST(ipc, adopt_rejects_nonblocking_endpoint) {
    auto [left, right] = IpcChannel::make_pair();
    const int duplicate = ::dup(left.native_handle());
    ASSERT_GE(duplicate, 0);
    const int flags = ::fcntl(duplicate, F_GETFL);
    ASSERT_GE(flags, 0);
    ASSERT_EQ(::fcntl(duplicate, F_SETFL, flags | O_NONBLOCK), 0);
    EXPECT_THROW((void)IpcChannel::adopt(duplicate), std::system_error);
    EXPECT_EQ(::fcntl(duplicate, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
}

TEST(ipc, local_shutdown_wakes_blocked_reader) {
    using namespace std::chrono_literals;
    auto [local, silent_peer] = IpcChannel::make_pair();
    std::promise<void> started;
    auto reader = std::async(std::launch::async, [&] {
        started.set_value();
        return local.receive();
    });
    started.get_future().wait();
    EXPECT_EQ(reader.wait_for(25ms), std::future_status::timeout);
    local.shutdown();
    local.shutdown();
    const auto ready = reader.wait_for(2s);
    if (ready != std::future_status::ready) silent_peer.close();
    EXPECT_EQ(ready, std::future_status::ready);
    EXPECT_FALSE(reader.get());
    EXPECT_FALSE(local.send({}));
    EXPECT_FALSE(silent_peer.receive());
}

TEST(ipc, local_shutdown_wakes_writer_with_full_socket) {
    using namespace std::chrono_literals;
    auto [local, silent_peer] = IpcChannel::make_pair();
    Packet wire(1 + IpcChannel::max_payload_size, std::byte{1});
    // Fill the actual kernel queue with records the same size as send() below.
    ssize_t n;
    do {
        n = ::send(local.native_handle(), wire.data(), wire.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (n >= 0 || errno == EINTR);
    ASSERT_EQ(errno, EAGAIN);
    std::promise<void> started;
    auto writer = std::async(std::launch::async, [&] {
        started.set_value();
        return local.send(std::span(wire).subspan(1));
    });
    started.get_future().wait();
    EXPECT_EQ(writer.wait_for(25ms), std::future_status::timeout);
    local.shutdown();
    const auto ready = writer.wait_for(2s);
    if (ready != std::future_status::ready) silent_peer.close();
    EXPECT_EQ(ready, std::future_status::ready);
    EXPECT_FALSE(writer.get());
}

TEST(ipc, malformed_wire_packet_is_consumed_without_truncating_next_message) {
    auto [writer, reader] = IpcChannel::make_pair();
    Packet malformed(IpcChannel::max_payload_size + 16, std::byte{1});
    ASSERT_EQ(::send(writer.native_handle(), malformed.data(), malformed.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(malformed.size()));
    const std::byte invalid_marker{0xff};
    ASSERT_EQ(::send(writer.native_handle(), &invalid_marker, 1, MSG_NOSIGNAL), 1);
    ASSERT_TRUE(writer.send({}));
    EXPECT_THROW((void)reader.receive(), std::system_error);
    EXPECT_THROW((void)reader.receive(), std::system_error);
    EXPECT_EQ(reader.receive(), Packet{});
}
}  // namespace
