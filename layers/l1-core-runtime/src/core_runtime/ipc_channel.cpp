#include "core_runtime/ipc_channel.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <sys/socket.h>
#include <unistd.h>

namespace meili::runtime {
namespace {

// Every packet has a marker so even an empty payload is distinct from EOF.
constexpr std::byte packet_marker{1};

bool peer_closed(int error) noexcept {
    return error == EPIPE || error == ECONNRESET || error == ENOTCONN;
}

}  // namespace

std::pair<IpcChannel, IpcChannel> IpcChannel::make_pair() {
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) == -1) {
        throw std::system_error(errno, std::generic_category(), "IPC socketpair");
    }
    return {IpcChannel(fds[0]), IpcChannel(fds[1])};
}

IpcChannel IpcChannel::adopt(int owned_fd) {
    IpcChannel endpoint(owned_fd);
    int type{};
    socklen_t type_size = sizeof(type);
    if (::getsockopt(owned_fd, SOL_SOCKET, SO_TYPE, &type, &type_size) == -1) {
        throw std::system_error(errno, std::generic_category(), "IPC socket type");
    }
    sockaddr_storage peer{};
    socklen_t peer_size = sizeof(peer);
    if (::getpeername(owned_fd, reinterpret_cast<sockaddr*>(&peer), &peer_size) == -1) {
        throw std::system_error(errno, std::generic_category(), "IPC peer address");
    }
    if (type != SOCK_SEQPACKET || peer.ss_family != AF_UNIX) {
        throw std::system_error(std::make_error_code(std::errc::protocol_not_supported), "IPC endpoint");
    }
    const int status = ::fcntl(owned_fd, F_GETFL);
    if (status == -1) throw std::system_error(errno, std::generic_category(), "IPC file status");
    if ((status & O_NONBLOCK) != 0) {
        throw std::system_error(std::make_error_code(std::errc::invalid_argument), "IPC nonblocking endpoint");
    }
    if (::fcntl(owned_fd, F_SETFD, FD_CLOEXEC) == -1) {
        throw std::system_error(errno, std::generic_category(), "IPC close-on-exec");
    }
    return endpoint;
}

IpcChannel::IpcChannel(IpcChannel&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

IpcChannel& IpcChannel::operator=(IpcChannel&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

IpcChannel::~IpcChannel() { close(); }

void IpcChannel::shutdown() const {
    if (fd_ == -1) return;
    if (::shutdown(fd_, SHUT_RDWR) == -1 && !peer_closed(errno)) {
        throw std::system_error(errno, std::generic_category(), "IPC shutdown");
    }
}

void IpcChannel::close() noexcept {
    if (fd_ != -1) ::close(std::exchange(fd_, -1));
}

bool IpcChannel::send(std::span<const std::byte> payload) const {
    if (payload.size() > max_payload_size) throw std::length_error("IPC payload exceeds 4096 bytes");
    if (fd_ == -1) return false;

    std::array<std::byte, 1 + max_payload_size> packet;
    packet.front() = packet_marker;
    std::copy(payload.begin(), payload.end(), packet.begin() + 1);
    const auto size = payload.size() + 1;
    ssize_t sent;
    do {
        sent = ::send(fd_, packet.data(), size, MSG_NOSIGNAL);
    } while (sent == -1 && errno == EINTR);
    if (sent == -1) {
        if (peer_closed(errno)) return false;
        throw std::system_error(errno, std::generic_category(), "IPC send");
    }
    if (static_cast<std::size_t>(sent) != size) {
        throw std::system_error(std::make_error_code(std::errc::io_error), "IPC short packet send");
    }
    return true;
}

std::optional<std::vector<std::byte>> IpcChannel::receive() const {
    if (fd_ == -1) return std::nullopt;
    // One extra byte detects oversize records even when recv truncates a packet.
    std::array<std::byte, 1 + max_payload_size + 1> packet;
    ssize_t received;
    do {
        received = ::recv(fd_, packet.data(), packet.size(), 0);
    } while (received == -1 && errno == EINTR);
    if (received == -1) {
        if (peer_closed(errno)) return std::nullopt;
        throw std::system_error(errno, std::generic_category(), "IPC receive");
    }
    if (received == 0) return std::nullopt;
    if (static_cast<std::size_t>(received) == packet.size() || packet.front() != packet_marker) {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "IPC invalid packet");
    }
    return std::vector<std::byte>(packet.begin() + 1, packet.begin() + received);
}

}  // namespace meili::runtime
