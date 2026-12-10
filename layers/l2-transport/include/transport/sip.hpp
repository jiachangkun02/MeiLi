#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace meili::transport {

using SipCallId = std::uint64_t;

enum class SipEventType { incoming, established, ended };

struct SipEvent {
    SipEventType type;
    SipCallId call;
    int status;
    // Peer offer on incoming calls, peer answer on established outgoing calls.
    std::string sdp;
};

// Direct SIP over UDP on an IPv4 interface. The endpoint owns its reactor.
// Call IDs belong to one endpoint and expire when the dialog ends.
class SipEndpoint {
public:
    explicit SipEndpoint(const std::string& bind_ipv4, std::uint16_t port = 0);
    ~SipEndpoint();
    SipEndpoint(const SipEndpoint&) = delete;
    SipEndpoint& operator=(const SipEndpoint&) = delete;

    [[nodiscard]] std::string uri() const;
    [[nodiscard]] SipCallId invite(const std::string& destination, const std::string& sdp_offer);
    void answer(SipCallId call, const std::string& sdp_answer);
    void reject(SipCallId call, int status = 486);
    // Sends CANCEL before establishment, BYE after establishment.
    void hangup(SipCallId call);
    [[nodiscard]] std::optional<SipEvent> wait_event(std::chrono::milliseconds timeout);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace meili::transport
