#include "transport/websocket.hpp"

#include <gtest/gtest.h>

#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/buffers_to_string.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

#include <array>
#include <chrono>
#include <future>
#include <string>
#include <system_error>

namespace {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using tcp = asio::ip::tcp;
using WirePeer = ws::stream<tcp::socket>;
using namespace meili::transport;

struct LoopbackServer {
    asio::io_context io;
    tcp::acceptor listener{io, {asio::ip::address_v4::loopback(), 0}};
};

void expect_normal_close(WirePeer& peer) {
    beast::flat_buffer buffer;
    beast::error_code error;
    peer.read(buffer, error);
    EXPECT_EQ(error, ws::error::closed);
    EXPECT_EQ(peer.reason().code, ws::close_code::normal);
}

WebSocketConnection connect_wire_client(WirePeer& peer) {
    WebSocketListener service{"127.0.0.1"};
    const auto port = service.port();
    auto accepting = std::async(std::launch::async, [&] { return service.accept(); });
    peer.next_layer().connect({asio::ip::address_v4::loopback(), port});
    peer.handshake("127.0.0.1:" + std::to_string(port), "/");
    return accepting.get();
}

void read_close_frame(tcp::socket& socket, ws::close_code code) {
    // Read at the TCP layer so Beast cannot automatically finish the close.
    std::array<unsigned char, 4> actual{};
    asio::read(socket, asio::buffer(actual));
    const std::array<unsigned char, 4> expected{
        0x88, 0x02, static_cast<unsigned char>(code >> 8),
        static_cast<unsigned char>(code & 0xff)};
    EXPECT_EQ(actual, expected);
}

void expect_error_while_peer_remains_open(tcp::socket& socket, auto operation) {
    using namespace std::chrono_literals;
    auto pending = std::async(std::launch::async, operation);
    const auto status = pending.wait_for(8s);
    // Release a stuck implementation even when the assertion below fails.
    beast::error_code ignored;
    socket.close(ignored);
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_THROW(pending.get(), std::system_error);
}

TEST(websocket, client_upgrades_requested_target_and_sends_normal_close) {
    LoopbackServer service;
    const auto port = service.listener.local_endpoint().port();
    const std::string binary{"\x00\x81Z\xff", 4};
    auto served = std::async(std::launch::async, [&] {
        WirePeer peer{service.listener.accept()};
        beast::flat_buffer buffer;
        http::request<http::empty_body> request;
        http::read(peer.next_layer(), buffer, request);
        EXPECT_TRUE(ws::is_upgrade(request));
        EXPECT_EQ(std::string(request.target()), "/voice?track=left");
        peer.accept(request);
        peer.read(buffer);
        EXPECT_TRUE(peer.got_text());
        EXPECT_EQ(beast::buffers_to_string(buffer.data()), "ready");
        peer.binary(true);
        peer.write_some(false, asio::buffer(binary.data(), 1));
        peer.write_some(true, asio::buffer(binary.data() + 1, binary.size() - 1));
        expect_normal_close(peer);
    });

    auto client = WebSocketConnection::connect("127.0.0.1", port, "/voice?track=left");
    client.send({WebSocketMessageType::text, "ready"});
    auto reply = client.receive();
    EXPECT_TRUE(reply);
    if (reply) {
        EXPECT_EQ(reply->type, WebSocketMessageType::binary);
        EXPECT_EQ(reply->payload, binary);
    }
    client.close();
    served.get();
    EXPECT_FALSE(client.receive());
    EXPECT_NO_THROW(client.close());
}

TEST(websocket, listener_returns_http_101_and_initiates_normal_close) {
    WebSocketListener service{"127.0.0.1"};
    const auto port = service.port();
    ASSERT_NE(port, 0);
    auto dialed = std::async(std::launch::async, [port] {
        asio::io_context io;
        WirePeer peer{io};
        peer.next_layer().connect({asio::ip::address_v4::loopback(), port});
        ws::response_type response;
        peer.handshake(response, "127.0.0.1:" + std::to_string(port), "/");
        EXPECT_EQ(response.result(), http::status::switching_protocols);
        expect_normal_close(peer);
    });
    auto server = service.accept();
    server.close();
    dialed.get();
    EXPECT_FALSE(server.receive());
    EXPECT_NO_THROW(server.close());
}

TEST(websocket, close_times_out_if_peer_keeps_tcp_open_after_close_frame) {
    asio::io_context io;
    WirePeer peer{io};
    auto& socket = peer.next_layer();
    auto server = connect_wire_client(peer);

    // A masked client Close(1000). Keep the TCP write half open after the reply.
    const std::array<unsigned char, 8> masked_close{
        0x88, 0x82, 0x10, 0x20, 0x30, 0x40, 0x03 ^ 0x10, 0xe8 ^ 0x20};
    asio::write(socket, asio::buffer(masked_close));
    read_close_frame(socket, ws::close_code::normal);
    expect_error_while_peer_remains_open(socket, [&] { server.close(); });
    EXPECT_THROW((void)server.receive(), std::system_error);
}

TEST(websocket, receive_times_out_when_peer_keeps_tcp_open_after_size_rejection) {
    asio::io_context io;
    WirePeer peer{io};
    auto server = connect_wire_client(peer);
    peer.binary(true);
    const std::string exact(1024 * 1024, 'x');
    peer.write_some(false, asio::buffer(exact));
    peer.write_some(true, asio::buffer("y", 1));
    read_close_frame(peer.next_layer(), ws::close_code::too_big);
    expect_error_while_peer_remains_open(peer.next_layer(), [&] { (void)server.receive(); });
}

TEST(websocket, client_rejects_http_response_without_an_upgrade) {
    LoopbackServer service;
    const auto port = service.listener.local_endpoint().port();
    auto served = std::async(std::launch::async, [&] {
        auto socket = service.listener.accept();
        beast::flat_buffer buffer;
        http::request<http::empty_body> request;
        http::read(socket, buffer, request);
        EXPECT_TRUE(ws::is_upgrade(request));
        http::response<http::string_body> refused{http::status::forbidden, 11};
        refused.body() = "upgrade declined";
        refused.prepare_payload();
        http::write(socket, refused);
    });
    EXPECT_THROW((void)WebSocketConnection::connect("127.0.0.1", port), std::system_error);
    served.get();
}

TEST(websocket, tcp_loss_after_a_delivered_message_is_an_error) {
    WebSocketListener service{"127.0.0.1"};
    const auto port = service.port();
    auto dialed = std::async(std::launch::async, [port] {
        asio::io_context io;
        WirePeer peer{io};
        peer.next_layer().connect({asio::ip::address_v4::loopback(), port});
        peer.handshake("127.0.0.1:" + std::to_string(port), "/");
        peer.text(true);
        const std::string final_message = "before TCP loss";
        peer.write(asio::buffer(final_message));
        peer.next_layer().shutdown(tcp::socket::shutdown_send);
        peer.next_layer().close(); // No WebSocket close frame was sent.
    });
    auto server = service.accept();
    dialed.get();
    const auto received = server.receive();
    ASSERT_TRUE(received);
    EXPECT_EQ(received->type, WebSocketMessageType::text);
    EXPECT_EQ(received->payload, "before TCP loss");
    EXPECT_THROW((void)server.receive(), std::system_error);
}

TEST(websocket, receives_a_full_size_message_and_rejects_one_more_byte) {
    constexpr std::size_t limit = 1024 * 1024;
    const std::string exact(limit, 'x');
    WebSocketListener service{"127.0.0.1"};
    const auto port = service.port();
    auto dialed = std::async(std::launch::async, [&, port] {
        asio::io_context io;
        WirePeer peer{io};
        peer.next_layer().connect({asio::ip::address_v4::loopback(), port});
        peer.handshake("127.0.0.1:" + std::to_string(port), "/");
        peer.binary(true);
        // A legal exact-limit message may end with an empty continuation frame.
        peer.write_some(false, asio::buffer(exact));
        peer.write_some(true, asio::const_buffer{});
        peer.write(asio::buffer(exact + "y"));
        beast::flat_buffer buffer;
        beast::error_code error;
        peer.read(buffer, error);
        EXPECT_EQ(error, ws::error::closed);
        EXPECT_EQ(peer.reason().code, ws::close_code::too_big);
    });
    auto server = service.accept();
    const auto boundary = server.receive();
    EXPECT_TRUE(boundary);
    if (boundary) {
        EXPECT_EQ(boundary->type, WebSocketMessageType::binary);
        EXPECT_EQ(boundary->payload.size(), limit);
        EXPECT_TRUE(boundary->payload == exact);
    }
    EXPECT_THROW((void)server.receive(), std::system_error);
    dialed.get();
}
} // namespace
