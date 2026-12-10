#include "transport/websocket.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>
#include <future>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
using namespace meili::transport;

static_assert(!std::is_copy_constructible_v<WebSocketConnection>);
static_assert(std::is_nothrow_move_constructible_v<WebSocketConnection>);

std::pair<WebSocketConnection, WebSocketConnection> connect_pair() {
    WebSocketListener listener{"127.0.0.1", 0};
    auto dial = std::async(std::launch::async, [&] {
        return WebSocketConnection::connect("127.0.0.1", listener.port());
    });
    auto server = listener.accept();
    return {dial.get(), std::move(server)};
}

void expect_message(const std::optional<WebSocketMessage>& result,
                    const WebSocketMessage& expected) {
    ASSERT_TRUE(result);
    EXPECT_EQ(result->type, expected.type);
    EXPECT_EQ(result->payload, expected.payload);
}

TEST(websocket, exchanges_ordered_text_and_binary_messages_in_both_directions) {
    auto [client, server] = connect_pair();
    const std::vector<WebSocketMessage> from_server{
        {WebSocketMessageType::text, "服务端已就绪"},
        {WebSocketMessageType::binary, std::string{"\0\xff\0", 3}},
        {WebSocketMessageType::text, ""},
        {WebSocketMessageType::binary, ""},
    };
    const std::vector<WebSocketMessage> from_client{
        {WebSocketMessageType::binary, std::string{"C\0S", 3}},
        {WebSocketMessageType::text, "收到 ✓"},
    };
    for (const auto& message : from_server) server.send(message);
    for (const auto& message : from_client) client.send(message);
    for (const auto& message : from_client) expect_message(server.receive(), message);
    for (const auto& message : from_server) expect_message(client.receive(), message);
}

TEST(websocket, each_endpoint_can_send_while_its_receive_is_pending) {
    auto [client, server] = connect_pair();
    std::promise<void> client_started;
    std::promise<void> server_started;
    auto client_read = std::async(std::launch::async, [&] {
        client_started.set_value();
        return client.receive();
    });
    auto server_read = std::async(std::launch::async, [&] {
        server_started.set_value();
        return server.receive();
    });
    client_started.get_future().get();
    server_started.get_future().get();
    EXPECT_EQ(client_read.wait_for(25ms), std::future_status::timeout);
    EXPECT_EQ(server_read.wait_for(25ms), std::future_status::timeout);
    const WebSocketMessage first{WebSocketMessageType::binary, "audio"};
    const WebSocketMessage second{WebSocketMessageType::text, "ready"};
    client.send(first);
    server.send(second);
    expect_message(client_read.get(), second);
    expect_message(server_read.get(), first);
}

TEST(websocket, local_close_wakes_pending_receive_and_remains_closed) {
    auto [client, server] = connect_pair();
    std::promise<void> started;
    auto pending = std::async(std::launch::async, [&] {
        started.set_value();
        return server.receive();
    });
    started.get_future().get();
    EXPECT_EQ(pending.wait_for(25ms), std::future_status::timeout);
    auto remote = std::async(std::launch::async, [&] { return client.receive(); });
    server.close();
    EXPECT_FALSE(pending.get());
    EXPECT_FALSE(remote.get());
    EXPECT_FALSE(client.receive());
    EXPECT_FALSE(server.receive());
    EXPECT_THROW(server.send({WebSocketMessageType::text, "late"}), std::logic_error);
    EXPECT_THROW(client.send({WebSocketMessageType::binary, ""}), std::logic_error);
    EXPECT_NO_THROW(server.close());
    EXPECT_NO_THROW(client.close());
}

TEST(websocket, drains_ordered_messages_sent_before_peer_close) {
    auto [client, server] = connect_pair();
    std::vector<WebSocketMessage> batch;
    for (int n = 0; n < 9; ++n) {
        batch.push_back({WebSocketMessageType::text, "queued-" + std::to_string(n)});
        server.send(batch.back());
    }
    auto closing = std::async(std::launch::async, [&] { server.close(); });
    for (const auto& expected : batch) expect_message(client.receive(), expected);
    EXPECT_FALSE(client.receive());
    EXPECT_FALSE(client.receive());
    closing.get();
}

TEST(websocket, rejects_invalid_text_and_oversize_send_then_delivers_valid_data) {
    auto [client, server] = connect_pair();
    const std::string invalid_utf8{"\xc3(", 2};
    EXPECT_THROW(client.send({WebSocketMessageType::text, invalid_utf8}), std::invalid_argument);
    EXPECT_THROW(client.send({WebSocketMessageType::binary, std::string(1024 * 1024 + 1, 'z')}),
                 std::length_error);
    // The same bytes are valid application data in a binary message.
    const WebSocketMessage valid{WebSocketMessageType::binary, invalid_utf8};
    client.send(valid);
    expect_message(server.receive(), valid);
}
} // namespace
