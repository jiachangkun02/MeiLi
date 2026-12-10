#include "transport/sip.hpp"

#include <gtest/gtest.h>
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <stdexcept>
#include <string>

namespace {
using namespace meili::transport;
using namespace std::chrono_literals;

struct WirePeer {
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_in local{};
    sockaddr_in caller{};

    ~WirePeer() { if (fd >= 0) ::close(fd); }

    void open() {
        ASSERT_GE(fd, 0);
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ASSERT_EQ(::bind(fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)), 0);
        socklen_t size = sizeof(local);
        ASSERT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &size), 0);
    }

    std::string receive() {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 2000) != 1) throw std::runtime_error("SIP peer timed out");
        std::array<char, 4096> buffer;
        socklen_t size = sizeof(caller);
        const auto n = ::recvfrom(fd, buffer.data(), buffer.size(), 0,
                                  reinterpret_cast<sockaddr*>(&caller), &size);
        if (n < 0) throw std::runtime_error("SIP peer failed to receive");
        return {buffer.data(), static_cast<std::size_t>(n)};
    }
};

std::string field(const std::string& message, const std::string& name) {
    const auto start = message.find("\r\n" + name + ": ");
    if (start == message.npos) throw std::runtime_error("missing SIP field: " + name);
    const auto content = start + name.size() + 4;
    return message.substr(content, message.find("\r\n", content) - content);
}

TEST(sip, authentication_challenges_end_each_call_and_release_its_slot) {
    SipEndpoint caller("127.0.0.1");
    WirePeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.open());
    const auto uri = "sip:gateway@127.0.0.1:" + std::to_string(ntohs(peer.local.sin_port)) + ";transport=udp";
    const std::string offer = "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=call\r\nc=IN IP4 127.0.0.1\r\n"
                              "t=0 0\r\nm=audio 12000 RTP/AVP 0\r\n";
    // Cross the 32-dialog limit so that an emitted event with a leaked slot fails too.
    for (int i = 0; i < 33; ++i) {
        const int status = i % 2 ? 407 : 401;
        SCOPED_TRACE(i);
        auto id = caller.invite(uri, offer);
        const auto invite = peer.receive();
        ASSERT_TRUE(invite.starts_with("INVITE "));
        const auto phrase = status == 401 ? "401 Unauthorized" : "407 Proxy Authentication Required";
        const auto challenge = status == 401 ? "WWW-Authenticate" : "Proxy-Authenticate";
        const auto reply = std::string("SIP/2.0 ") + phrase + "\r\nVia: " + field(invite, "Via") +
                           "\r\nFrom: " + field(invite, "From") + "\r\nTo: " + field(invite, "To") +
                           ";tag=gateway\r\nCall-ID: " + field(invite, "Call-ID") + "\r\nCSeq: " +
                           field(invite, "CSeq") + "\r\n" + challenge +
                           ": Digest realm=\"local\", nonce=\"call-test\", algorithm=MD5\r\nContent-Length: 0\r\n\r\n";
        ASSERT_EQ(::sendto(peer.fd, reply.data(), reply.size(), 0,
                           reinterpret_cast<const sockaddr*>(&peer.caller), sizeof(peer.caller)),
                  static_cast<ssize_t>(reply.size()));
        const auto ack = peer.receive();
        ASSERT_TRUE(ack.starts_with("ACK "));
        ASSERT_EQ(field(ack, "Call-ID"), field(invite, "Call-ID"));
        const auto ended = caller.wait_event(2s);
        ASSERT_TRUE(ended);
        EXPECT_EQ(ended->type, SipEventType::ended);
        EXPECT_EQ(ended->status, status);
        EXPECT_EQ(ended->call, id);
        EXPECT_THROW(caller.hangup(id), std::logic_error);
    }
    EXPECT_FALSE(caller.wait_event(20ms));
}
} // namespace
