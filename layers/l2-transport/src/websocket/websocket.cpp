#include "transport/websocket.hpp"

#include <utility>
#include <boost/asio/connect.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core/buffers_to_string.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/websocket/stream.hpp>
#include <boost/locale/utf.hpp>

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace meili::transport {
namespace {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace ws = beast::websocket;
using Tcp = net::ip::tcp;
using Error = boost::system::error_code;
using Incoming = std::optional<WebSocketMessage>;

constexpr std::size_t message_limit = 1024 * 1024;
constexpr std::size_t queue_limit = 4;
constexpr auto operation_timeout = std::chrono::seconds(5);

// Beast also tears down after sending its own protocol-error Close. Hook its
// transport customization point so this path shares the same close deadline.
class TeardownStream : public beast::tcp_stream {
public:
    TeardownStream(net::io_context& io, std::function<void()> on_teardown)
        : beast::tcp_stream(io), on_teardown_(std::move(on_teardown)) {}

    template<class Handler>
    friend void async_teardown(beast::role_type role, TeardownStream& stream, Handler&& done) {
        stream.on_teardown_();
        ws::async_teardown(role, stream.socket(), std::forward<Handler>(done));
    }

private:
    std::function<void()> on_teardown_;
};

std::system_error transport_error(Error ec, const char* what) {
    return std::system_error(static_cast<std::error_code>(ec), what);
}

bool http_token_bytes(const std::string& field) {
    return std::all_of(field.begin(), field.end(), [](unsigned char c) {
        return c > 0x20 && c < 0x7f;
    });
}

struct Destination {
    std::string hostname;
    std::string authority;
};

Destination destination(const std::string& host, std::uint16_t port, const std::string& target) {
    if (!port || host.empty() || !http_token_bytes(host) || host.find_first_of("/?#@\\") != std::string::npos) {
        throw std::invalid_argument("invalid WebSocket host or port");
    }
    if (target.empty() || target.front() != '/' || !http_token_bytes(target) || target.find('#') != std::string::npos) {
        throw std::invalid_argument("WebSocket target must be an HTTP origin-form path");
    }
    Destination result{host, host};
    if (host.find_first_of("[]:") != std::string::npos) {
        if (host.front() == '[' && host.back() == ']') result.hostname = host.substr(1, host.size() - 2);
        Error ec;
        net::ip::make_address_v6(result.hostname, ec);
        if (ec) throw std::invalid_argument("invalid WebSocket IPv6 address");
        result.authority = "[" + result.hostname + "]";
    }
    if (port != 80) result.authority += ":" + std::to_string(port);
    return result;
}

void validate(const WebSocketMessage& message) {
    if (message.payload.size() > message_limit) throw std::length_error("WebSocket message exceeds 1 MiB");
    if (message.type == WebSocketMessageType::binary) return;
    if (message.type != WebSocketMessageType::text) throw std::invalid_argument("unknown WebSocket message type");
    auto it = message.payload.begin();
    while (it != message.payload.end()) {
        const auto cp = boost::locale::utf::utf_traits<char>::decode(it, message.payload.end());
        if (!boost::locale::utf::is_valid_codepoint(cp)) throw std::invalid_argument("invalid UTF-8 text message");
    }
}

}  // namespace

struct WebSocketConnection::Impl {
    net::io_context io;
    ws::stream<TeardownStream, false> stream{io, [this] { start_close_deadline(); }};
    // Beast needs writable scratch to inspect a final continuation even when
    // the message is already at its limit. read_message_max enforces the wire limit.
    beast::flat_buffer buffer{message_limit + 1};
    net::steady_timer write_deadline{io};
    net::steady_timer close_deadline{io};
    std::thread worker;
    std::optional<net::executor_work_guard<net::io_context::executor_type>> work;

    enum class State { open, closing, done };
    State state = State::open;
    Error failure;
    std::deque<WebSocketMessage> inbox;
    bool reading = false;
    bool close_timer_started = false;
    std::shared_ptr<std::promise<Incoming>> reader;
    std::shared_ptr<std::promise<void>> closer;
    // Concurrent reads and writes use separate paths. Serialize send/close calls
    // with each other to keep at most one application write active on Beast.
    std::mutex write_mutex;

    Impl() {
        stream.read_message_max(message_limit);
        stream.set_option(ws::stream_base::timeout{operation_timeout, ws::stream_base::none(), false});
        stream.control_callback([this](ws::frame_type type, beast::string_view) {
            if (type == ws::frame_type::close) start_close_deadline();
        });
    }

    ~Impl() {
        if (!worker.joinable()) return;
        // Cancel on the owning executor. Let all canceled handlers finish before
        // destroying their read buffers and transport, without waiting on a peer.
        net::post(io, [this] {
            state = State::done;
            Error ignored;
            stream.next_layer().socket().close(ignored);
            write_deadline.cancel();
            close_deadline.cancel();
            work.reset();
        });
        worker.join();
    }

    // During setup the caller owns the executor. Once handshake finishes, the
    // worker takes ownership for the rest of the connection lifetime.
    template<class Start>
    void setup(const char* operation, Start start) {
        std::optional<Error> result;
        start([&](Error ec) { result = ec; });
        while (!result) io.run_one();
        io.restart();
        if (*result) throw transport_error(*result, operation);
    }

    void run() {
        work.emplace(io.get_executor());
        arm_read();
        worker = std::thread([this] { io.run(); });
    }

    template<class T, class Start>
    T dispatch(Start start) {
        auto reply = std::make_shared<std::promise<T>>();
        auto result = reply->get_future();
        net::post(io, [start = std::move(start), reply] {
            try {
                start(reply);
            } catch (...) {
                reply->set_exception(std::current_exception());
            }
        });
        return result.get();
    }

    // A peer may send a valid Close and then keep its TCP half open during
    // Beast's teardown. Bound that wait regardless of who initiates the close.
    void start_close_deadline() {
        if (close_timer_started || state == State::done) return;
        close_timer_started = true;
        close_deadline.expires_after(operation_timeout);
        close_deadline.async_wait([this](Error ec) {
            if (!ec) finish(net::error::timed_out);
        });
    }

    void finish(Error ec) {
        if (state == State::done) return;
        state = State::done;
        failure = ec;
        Error ignored;
        stream.next_layer().socket().close(ignored);
        close_deadline.cancel();
        if (reader) {
            if (ec) reader->set_exception(std::make_exception_ptr(transport_error(ec, "WebSocket receive")));
            else reader->set_value(std::nullopt);
            reader.reset();
        }
        if (closer) {
            if (ec) closer->set_exception(std::make_exception_ptr(transport_error(ec, "WebSocket close")));
            else closer->set_value();
            closer.reset();
        }
    }

    void arm_read() {
        if (reading || state != State::open || inbox.size() == queue_limit) return;
        reading = true;
        stream.async_read(buffer, [this](Error ec, std::size_t) {
            reading = false;
            if (state == State::done) return;
            if (ec) {
                // async_close takes over the protocol read and reports its result.
                if (ec == net::error::operation_aborted && state == State::closing) return;
                finish(ec == ws::error::closed ? Error{} : ec);
                return;
            }
            WebSocketMessage message{stream.got_text() ? WebSocketMessageType::text : WebSocketMessageType::binary,
                                     beast::buffers_to_string(buffer.data())};
            buffer.consume(buffer.size());
            if (reader) {
                reader->set_value(std::move(message));
                reader.reset();
            } else {
                inbox.push_back(std::move(message));
            }
            arm_read();
        });
    }
};

WebSocketConnection::WebSocketConnection(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WebSocketConnection::WebSocketConnection(WebSocketConnection&&) noexcept = default;
WebSocketConnection& WebSocketConnection::operator=(WebSocketConnection&&) noexcept = default;
WebSocketConnection::~WebSocketConnection() = default;

WebSocketConnection WebSocketConnection::connect(const std::string& host, std::uint16_t port,
                                                const std::string& target) {
    const auto endpoint = destination(host, port, target);
    auto impl = std::make_unique<Impl>();
    Tcp::resolver resolver{impl->io};
    Error ec;
    const auto addresses = resolver.resolve(endpoint.hostname, std::to_string(port), ec);
    if (ec) throw transport_error(ec, "resolve WebSocket host");
    auto& tcp = impl->stream.next_layer();
    tcp.expires_after(operation_timeout);
    impl->setup("connect WebSocket TCP", [&](auto done) {
        tcp.async_connect(addresses, [done](Error error, const Tcp::endpoint&) { done(error); });
    });
    tcp.expires_never();
    impl->setup("WebSocket client handshake", [&](auto done) {
        impl->stream.async_handshake(endpoint.authority, target, done);
    });
    impl->run();
    return WebSocketConnection(std::move(impl));
}

void WebSocketConnection::send(const WebSocketMessage& message) {
    if (!impl_) throw std::logic_error("WebSocket connection has been moved");
    auto& c = *impl_;
    std::lock_guard lock(c.write_mutex);
    c.dispatch<void>([&](auto reply) {
        if (c.failure) throw transport_error(c.failure, "WebSocket send");
        if (c.state != Impl::State::open || !c.stream.is_open()) throw std::logic_error("WebSocket is closed");
        validate(message);
        c.stream.text(message.type == WebSocketMessageType::text);
        c.write_deadline.expires_after(operation_timeout);
        c.write_deadline.async_wait([&c](Error ec) {
            if (!ec) c.finish(net::error::timed_out);
        });
        c.stream.async_write(net::buffer(message.payload), [&c, reply](Error ec, std::size_t) {
            c.write_deadline.cancel();
            if (ec || c.failure) {
                // A read may own the closing handshake. Let it report the real
                // reason instead of overwriting it with a canceled write.
                if (ec && (ec != net::error::operation_aborted || !c.reading)) c.finish(ec);
                const auto reason = c.failure ? c.failure : ec;
                reply->set_exception(std::make_exception_ptr(transport_error(reason, "WebSocket send")));
            } else {
                reply->set_value();
            }
        });
    });
}

Incoming WebSocketConnection::receive() {
    if (!impl_) return std::nullopt;
    auto& c = *impl_;
    return c.dispatch<Incoming>([&](auto reply) {
        if (!c.inbox.empty()) {
            auto message = std::move(c.inbox.front());
            c.inbox.pop_front();
            c.arm_read();
            reply->set_value(std::move(message));
        } else if (c.state == Impl::State::done) {
            if (c.failure) throw transport_error(c.failure, "WebSocket receive");
            reply->set_value(std::nullopt);
        } else {
            if (c.reader) throw std::logic_error("WebSocket already has a waiting reader");
            c.reader = reply;
        }
    });
}

void WebSocketConnection::close() {
    if (!impl_) return;
    auto& c = *impl_;
    std::lock_guard lock(c.write_mutex);
    c.dispatch<void>([&](auto reply) {
        if (c.state == Impl::State::done) {
            if (c.failure) throw transport_error(c.failure, "WebSocket close");
            reply->set_value();
            return;
        }
        c.state = Impl::State::closing;
        c.closer = reply;
        c.start_close_deadline();
        // An incoming close may already be tearing down the stream. Its
        // outstanding read will complete the close reply in that case.
        if (c.stream.is_open()) {
            c.stream.async_close(ws::close_code::normal, [&c](Error ec) {
                c.finish(ec == ws::error::closed ? Error{} : ec);
            });
        }
    });
}

struct WebSocketListener::Impl {
    net::io_context io;
    Tcp::acceptor acceptor{io};
    std::uint16_t port = 0;
};

WebSocketListener::WebSocketListener(const std::string& address, std::uint16_t port)
    : impl_(std::make_unique<Impl>()) {
    Error ec;
    const auto ip = net::ip::make_address(address, ec);
    if (ec) throw std::invalid_argument("listener requires a numeric IP address");
    Tcp::endpoint endpoint{ip, port};
    auto& acceptor = impl_->acceptor;
    acceptor.open(endpoint.protocol(), ec);
    if (ec) throw transport_error(ec, "open WebSocket listener");
    acceptor.bind(endpoint, ec);
    if (ec) throw transport_error(ec, "bind WebSocket listener");
    acceptor.listen(net::socket_base::max_listen_connections, ec);
    if (ec) throw transport_error(ec, "listen WebSocket");
    impl_->port = acceptor.local_endpoint(ec).port();
    if (ec) throw transport_error(ec, "query WebSocket listener");
}

WebSocketListener::~WebSocketListener() = default;
std::uint16_t WebSocketListener::port() const { return impl_->port; }

WebSocketConnection WebSocketListener::accept() {
    auto impl = std::make_unique<WebSocketConnection::Impl>();
    Error ec;
    impl_->acceptor.accept(impl->stream.next_layer().socket(), ec);
    if (ec) throw transport_error(ec, "accept WebSocket TCP");
    impl->setup("WebSocket server handshake", [&](auto done) { impl->stream.async_accept(done); });
    impl->run();
    return WebSocketConnection(std::move(impl));
}

}  // namespace meili::transport
