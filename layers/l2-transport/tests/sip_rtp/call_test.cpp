#include "transport/sip.hpp"
#include "transport/sip_rtp.hpp"

#include <gtest/gtest.h>

namespace {
using namespace meili::transport;
using namespace std::chrono_literals;

TEST(sip_rtp, sip_offer_and_answer_route_audio_then_bye_ends_dialog) {
    SipEndpoint alice("127.0.0.1"), bob("127.0.0.1");
    PcmuRtpPort microphone("127.0.0.1"), speaker("127.0.0.1");
    const auto outgoing = alice.invite(bob.uri(), microphone.offer());
    const auto incoming = bob.wait_event(4s);
    ASSERT_TRUE(incoming);
    ASSERT_EQ(incoming->type, SipEventType::incoming);
    bob.answer(incoming->call, speaker.answer(incoming->sdp));
    const auto connected = alice.wait_event(4s);
    ASSERT_TRUE(connected);
    ASSERT_EQ(connected->type, SipEventType::established);
    ASSERT_EQ(connected->call, outgoing);
    microphone.apply_answer(connected->sdp);
    const auto accepted = bob.wait_event(4s);
    ASSERT_TRUE(accepted);
    ASSERT_EQ(accepted->type, SipEventType::established);

    const std::vector<std::uint8_t> a(160, 0xff), b{0x7e, 0x3e, 0x1e, 0x80};
    microphone.send(a);
    speaker.send(b);
    const auto inbound = speaker.receive(1s);
    const auto reply = microphone.receive(1s);
    ASSERT_TRUE(inbound && reply);
    EXPECT_EQ(inbound->pcmu, a);
    EXPECT_EQ(reply->pcmu, b);

    alice.hangup(outgoing);
    const auto ended = bob.wait_event(4s);
    ASSERT_TRUE(ended);
    EXPECT_EQ(ended->type, SipEventType::ended);
    EXPECT_EQ(ended->call, incoming->call);
}
} // namespace
