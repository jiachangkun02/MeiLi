#include "transport/sip_rtp.hpp"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <unistd.h>
#include <poll.h>
#include <array>
#include <chrono>
#include <stdexcept>

namespace {
using meili::transport::PcmuRtpPort;
using namespace std::chrono_literals;

TEST(sip_rtp, negotiates_independent_ports_and_exchanges_pcmu_in_both_directions) {
    PcmuRtpPort caller("127.0.0.1"), callee("127.0.0.1");
    ASSERT_NE(caller.port(), callee.port());
    const auto offer = caller.offer();
    EXPECT_NE(offer.find("m=audio " + std::to_string(caller.port()) + " RTP/AVP 0"), std::string::npos);
    caller.apply_answer(callee.answer(offer));
    EXPECT_FALSE(caller.receive(1ms));

    std::vector<std::uint8_t> silence(160, 0xff);
    std::vector<std::uint8_t> next(80, 0x7f);
    caller.send(silence, true);
    caller.send(next);
    callee.send(next);
    const auto first = callee.receive(1s);
    const auto second = callee.receive(1s);
    const auto reply = caller.receive(1s);
    ASSERT_TRUE(first && second && reply);
    EXPECT_EQ(first->pcmu, silence);
    EXPECT_EQ(second->pcmu, next);
    EXPECT_EQ(reply->pcmu, next);
    EXPECT_TRUE(first->marker);
    EXPECT_FALSE(second->marker);
    EXPECT_EQ(second->ssrc, first->ssrc);
    EXPECT_EQ(second->sequence, static_cast<std::uint16_t>(first->sequence + 1));
    EXPECT_EQ(second->timestamp - first->timestamp, 160u);
}

TEST(sip_rtp, declines_incompatible_media_and_can_retry_a_valid_offer) {
    PcmuRtpPort caller("127.0.0.1"), callee("127.0.0.1");
    const auto offer = caller.offer();
    auto incompatible = offer;
    const auto index = incompatible.find(" RTP/AVP 0");
    ASSERT_NE(index, std::string::npos);
    incompatible.replace(index, 10, " RTP/AVP 8");
    EXPECT_THROW(callee.answer(incompatible), std::invalid_argument);
    EXPECT_THROW(callee.receive(0ms), std::logic_error);
    caller.apply_answer(callee.answer(offer));
    EXPECT_THROW(caller.send({}), std::invalid_argument);
    EXPECT_THROW(callee.receive(-1ms), std::invalid_argument);
    EXPECT_THROW(caller.offer(), std::logic_error);
}
TEST(sip_rtp, requires_unicast_addresses_for_local_bind_and_remote_media) {
    for (const std::string addr : {"0.0.0.0", "239.1.2.3", "255.255.255.255"}) {
        PcmuRtpPort port("127.0.0.1");
        SCOPED_TRACE(addr);
        EXPECT_THROW((void)PcmuRtpPort(addr), std::invalid_argument);
        const auto offer = "v=0\r\no=- 9 9 IN IP4 127.0.0.1\r\ns=call\r\nc=IN IP4 " + addr +
                           "\r\nt=0 0\r\nm=audio 8000 RTP/AVP 0\r\n";
        EXPECT_THROW(port.answer(offer), std::invalid_argument);
        port.offer();
        EXPECT_THROW(port.apply_answer(offer), std::invalid_argument);
    }
}

TEST(sip_rtp, interoperates_with_static_sdp_and_rtp_padding_and_extensions) {
    struct DatagramSocket {
        int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        ~DatagramSocket() { if (fd >= 0) ::close(fd); }
    } advertised, sender, other_host;
    ASSERT_GE(advertised.fd, 0);
    ASSERT_GE(sender.fd, 0);
    ASSERT_GE(other_host.fd, 0);
    sockaddr_in source{};
    source.sin_family = AF_INET;
    source.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(advertised.fd, reinterpret_cast<const sockaddr*>(&source), sizeof(source)), 0);
    socklen_t size = sizeof(source);
    ASSERT_EQ(::getsockname(advertised.fd, reinterpret_cast<sockaddr*>(&source), &size), 0);
    // The peer has separate RX and TX ports on its negotiated IP.
    sockaddr_in outbound = source;
    outbound.sin_port = 0;
    ASSERT_EQ(::bind(sender.fd, reinterpret_cast<const sockaddr*>(&outbound), sizeof(outbound)), 0);
    ASSERT_EQ(::inet_pton(AF_INET, "127.0.0.2", &outbound.sin_addr), 1);
    ASSERT_EQ(::bind(other_host.fd, reinterpret_cast<const sockaddr*>(&outbound), sizeof(outbound)), 0);
    PcmuRtpPort port("127.0.0.1");
    port.answer("v=0\r\no=- 9 9 IN IP4 127.0.0.1\r\ns=test\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio " +
                std::to_string(ntohs(source.sin_port)) + " RTP/AVP 0\r\n");
    sockaddr_in destination = source;
    destination.sin_port = htons(port.port());
    // One CSRC, one extension word, two bytes of PCMU and two padding bytes.
    std::array<std::uint8_t, 28> bytes{0xb1, 0x80, 0x12, 0x34, 0, 1, 0, 0,
                                      0, 0, 0, 0x42, 0, 0, 0, 0x22,
                                      0xbe, 0xde, 0, 1, 1, 2, 3, 4, 0x33, 0xff, 0, 2};
    const auto send_wire = [&](int fd) {
        return ::sendto(fd, bytes.data(), bytes.size(), 0,
                        reinterpret_cast<const sockaddr*>(&destination), sizeof(destination));
    };
    ASSERT_EQ(send_wire(other_host.fd), static_cast<ssize_t>(bytes.size()));
    EXPECT_FALSE(port.receive(20ms));
    bytes[1] = 8; // A different RTP payload type.
    ASSERT_EQ(send_wire(sender.fd), static_cast<ssize_t>(bytes.size()));
    bytes[1] = 0x80;
    ASSERT_EQ(send_wire(sender.fd), static_cast<ssize_t>(bytes.size()));
    const auto msg = port.receive(1s);
    ASSERT_TRUE(msg);
    EXPECT_EQ(msg->pcmu, (std::vector<std::uint8_t>{0x33, 0xff}));
    EXPECT_EQ(msg->sequence, 0x1234u);
    EXPECT_EQ(msg->timestamp, 0x10000u);
    EXPECT_EQ(msg->ssrc, 0x42u);
    EXPECT_TRUE(msg->marker);
    // Receiving from the alternate source must not retarget our own sends.
    const std::array<std::uint8_t, 2> reply{0x55, 0x03};
    port.send(reply);
    pollfd ready{advertised.fd, POLLIN, 0};
    ASSERT_EQ(::poll(&ready, 1, 1000), 1);
    std::array<std::uint8_t, 64> datagram{};
    ASSERT_EQ(::recv(advertised.fd, datagram.data(), datagram.size(), 0), 14);
    EXPECT_EQ(datagram[12], reply[0]);
    EXPECT_EQ(datagram[13], reply[1]);
    EXPECT_FALSE(port.receive(0ms));
}

TEST(sip_rtp, explicit_source_ip_is_filtered_independently_of_the_sdp_destination) {
    EXPECT_THROW(PcmuRtpPort("127.0.0.1", 0, "0.0.0.0"), std::invalid_argument);
    PcmuRtpPort port("127.0.0.1", 0, "127.0.0.2");
    PcmuRtpPort advertised_receiver("127.0.0.1"), configured_sender("127.0.0.2");

    const auto offer = port.offer();
    configured_sender.answer(offer);
    port.apply_answer(advertised_receiver.answer(offer));
    const std::array<std::uint8_t, 1> pcmu{0xf1};
    advertised_receiver.send(pcmu);
    EXPECT_FALSE(port.receive(20ms));
    configured_sender.send(pcmu);
    const auto incoming = port.receive(1s);
    ASSERT_TRUE(incoming);
    EXPECT_EQ(incoming->pcmu, (std::vector<std::uint8_t>{0xf1}));

    port.send(pcmu);
    const auto outgoing = advertised_receiver.receive(1s);
    ASSERT_TRUE(outgoing);
    EXPECT_EQ(outgoing->pcmu, incoming->pcmu);
    EXPECT_FALSE(configured_sender.receive(0ms));
}
} // namespace
