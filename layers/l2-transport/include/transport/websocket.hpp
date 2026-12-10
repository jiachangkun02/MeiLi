#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace meili::transport {

enum class WebSocketMessageType { text, binary };

struct WebSocketMessage {
    WebSocketMessageType type = WebSocketMessageType::text;
    std::string payload;
};

// Plain WebSocket over TCP. One caller can receive while another sends.
// close() can run concurrently with receive(). Finish all calls before
// moving or destroying the handle. Destruction releases the transport.
class WebSocketConnection {
public:
    static WebSocketConnection connect(const std::string& host, std::uint16_t port,
                                       const std::string& target = "/");
    ~WebSocketConnection();
    WebSocketConnection(WebSocketConnection&&) noexcept;
    WebSocketConnection& operator=(WebSocketConnection&&) noexcept;
    WebSocketConnection(const WebSocketConnection&) = delete;
    WebSocketConnection& operator=(const WebSocketConnection&) = delete;

    void send(const WebSocketMessage& message);
    // Delivers buffered messages before reporting clean EOF or a transport error.
    std::optional<WebSocketMessage> receive();
    // Completes the closing handshake or throws if the peer stalls during teardown.
    void close();

private:
    struct Impl;
    explicit WebSocketConnection(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
    friend class WebSocketListener;
};

// Bind immediately to a numeric address. Port 0 selects an available port.
// accept() blocks for a TCP peer and its WebSocket upgrade.
class WebSocketListener {
public:
    explicit WebSocketListener(const std::string& bind_address, std::uint16_t port = 0);
    ~WebSocketListener();
    WebSocketListener(const WebSocketListener&) = delete;
    WebSocketListener& operator=(const WebSocketListener&) = delete;
    [[nodiscard]] std::uint16_t port() const;
    WebSocketConnection accept();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace meili::transport
