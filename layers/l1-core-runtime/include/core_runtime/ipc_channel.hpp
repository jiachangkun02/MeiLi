#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace meili::runtime {

// Linux local, blocking, bidirectional control messages. Finish I/O on an endpoint
// before closing or moving it. A send and a receive can run concurrently.
class IpcChannel {
public:
    static constexpr std::size_t max_payload_size = 4096;

    [[nodiscard]] static std::pair<IpcChannel, IpcChannel> make_pair();
    // Take ownership of an inherited, connected blocking endpoint from make_pair()
    // (including on error). native_handle() borrows it for a spawn file action.
    [[nodiscard]] static IpcChannel adopt(int owned_fd);
    [[nodiscard]] int native_handle() const noexcept { return fd_; }

    IpcChannel(const IpcChannel&) = delete;
    IpcChannel& operator=(const IpcChannel&) = delete;
    IpcChannel(IpcChannel&& other) noexcept;
    IpcChannel& operator=(IpcChannel&& other) noexcept;
    ~IpcChannel();

    // A closed endpoint returns false. Payloads over the limit throw length_error.
    [[nodiscard]] bool send(std::span<const std::byte> payload) const;
    // An empty vector is a message. nullopt indicates closure.
    [[nodiscard]] std::optional<std::vector<std::byte>> receive() const;
    // Interrupt outstanding I/O in either direction. Safe alongside send/receive.
    // Already queued inbound packets may still be read before EOF.
    void shutdown() const;
    void close() noexcept;

private:
    explicit IpcChannel(int fd) noexcept : fd_(fd) {}
    int fd_;
};

}  // namespace meili::runtime
