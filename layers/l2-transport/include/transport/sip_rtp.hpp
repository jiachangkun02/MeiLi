#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace meili::transport {

struct PcmuRtpPacket {
    std::uint16_t sequence;
    std::uint32_t timestamp;
    std::uint32_t ssrc;
    bool marker;
    std::vector<std::uint8_t> pcmu;
};

// Single-dialog IPv4 RTP/AVP, static payload type 0 (8 kHz, mono).
// Complete negotiation before sending or receiving. One sender and one
// receiver can run concurrently. Destroy only after both calls have returned.
class PcmuRtpPort {
public:
    explicit PcmuRtpPort(const std::string& local_ipv4, std::uint16_t port = 0);
    // Accept any source port from the negotiated IP. Use this overload when a
    // trusted peer advertises a receive IP distinct from its sending IP.
    PcmuRtpPort(const std::string& local_ipv4, std::uint16_t port, const std::string& remote_source_ipv4);
    ~PcmuRtpPort();
    PcmuRtpPort(const PcmuRtpPort&) = delete;
    PcmuRtpPort& operator=(const PcmuRtpPort&) = delete;
    [[nodiscard]] std::uint16_t port() const noexcept;
    std::string offer();
    std::string answer(const std::string& remote_offer);
    void apply_answer(const std::string& remote_answer);
    void send(std::span<const std::uint8_t> pcmu, bool marker = false);
    std::optional<PcmuRtpPacket> receive(std::chrono::milliseconds timeout);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace meili::transport
