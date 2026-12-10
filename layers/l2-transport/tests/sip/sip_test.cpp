#include "transport/sip.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>
#include <string>

namespace {
using namespace meili::transport;
using namespace std::chrono_literals;

std::string pcmu_sdp(int port) {
    return "v=0\r\no=- 7 7 IN IP4 127.0.0.1\r\ns=voice\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
           "m=audio " + std::to_string(port) + " RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\n";
}

TEST(sip, established_dialog_exchanges_sdp_and_bye) {
    SipEndpoint caller("127.0.0.1"), callee("127.0.0.1");
    ASSERT_NE(caller.uri(), callee.uri());
    const auto id = caller.invite(callee.uri(), pcmu_sdp(10000));
    auto incoming = callee.wait_event(3s);
    ASSERT_TRUE(incoming);
    ASSERT_EQ(incoming->type, SipEventType::incoming);
    EXPECT_EQ(incoming->sdp, pcmu_sdp(10000));
    callee.answer(incoming->call, pcmu_sdp(11000));

    auto answered = caller.wait_event(3s);
    ASSERT_TRUE(answered);
    EXPECT_EQ(answered->type, SipEventType::established);
    EXPECT_EQ(answered->call, id);
    EXPECT_EQ(answered->sdp, pcmu_sdp(11000));
    auto acknowledged = callee.wait_event(3s);
    ASSERT_TRUE(acknowledged);
    EXPECT_EQ(acknowledged->type, SipEventType::established);
    EXPECT_EQ(acknowledged->call, incoming->call);
    callee.hangup(incoming->call);

    for (auto* endpoint : {&caller, &callee}) {
        const auto ended = endpoint->wait_event(3s);
        ASSERT_TRUE(ended);
        EXPECT_EQ(ended->type, SipEventType::ended);
        EXPECT_EQ(ended->status, 200);
        EXPECT_FALSE(endpoint->wait_event(5ms));
    }
}

TEST(sip, busy_and_cancel_have_distinct_statuses_without_establishing) {
    SipEndpoint caller("127.0.0.1"), callee("127.0.0.1");
    for (const int expected : {486, 487}) {
        const auto outgoing = caller.invite(callee.uri(), pcmu_sdp(10000));
        auto incoming = callee.wait_event(3s);
        ASSERT_TRUE(incoming);
        ASSERT_EQ(incoming->type, SipEventType::incoming);
        if (expected == 486) callee.reject(incoming->call, 486);
        else caller.hangup(outgoing);
        for (auto* endpoint : {&caller, &callee}) {
            const auto ended = endpoint->wait_event(3s);
            ASSERT_TRUE(ended);
            EXPECT_EQ(ended->type, SipEventType::ended);
            EXPECT_EQ(ended->status, expected);
        }
        EXPECT_THROW(caller.hangup(outgoing), std::logic_error);
    }
}

TEST(sip, two_overlapping_dialogs_keep_their_peer_sdp_and_final_status) {
    SipEndpoint caller("127.0.0.1"), callee("127.0.0.1");
    const auto first = caller.invite(callee.uri(), pcmu_sdp(10100));
    auto offer_a = callee.wait_event(3s);
    ASSERT_TRUE(offer_a);
    const auto second = caller.invite(callee.uri(), pcmu_sdp(10200));
    auto offer_b = callee.wait_event(3s);
    ASSERT_TRUE(offer_b);
    ASSERT_NE(first, second);
    ASSERT_NE(offer_a->call, offer_b->call);
    EXPECT_EQ(offer_a->sdp, pcmu_sdp(10100));
    EXPECT_EQ(offer_b->sdp, pcmu_sdp(10200));
    callee.answer(offer_b->call, pcmu_sdp(10300));
    auto accepted = caller.wait_event(3s);
    ASSERT_TRUE(accepted);
    EXPECT_EQ(accepted->type, SipEventType::established);
    EXPECT_EQ(accepted->call, second);
    EXPECT_EQ(accepted->sdp, pcmu_sdp(10300));
    auto confirmed = callee.wait_event(3s);
    ASSERT_TRUE(confirmed);
    EXPECT_EQ(confirmed->call, offer_b->call);

    callee.reject(offer_a->call, 603);
    auto rejected = caller.wait_event(3s);
    ASSERT_TRUE(rejected);
    EXPECT_EQ(rejected->type, SipEventType::ended);
    EXPECT_EQ(rejected->call, first);
    EXPECT_EQ(rejected->status, 603);
    auto local_reject = callee.wait_event(3s);
    ASSERT_TRUE(local_reject);
    EXPECT_EQ(local_reject->call, offer_a->call);
    caller.hangup(second);
    auto done = callee.wait_event(3s);
    ASSERT_TRUE(done);
    EXPECT_EQ(done->type, SipEventType::ended);
    EXPECT_EQ(done->call, offer_b->call);
    EXPECT_EQ(done->status, 200);
    auto local_end = caller.wait_event(3s);
    ASSERT_TRUE(local_end);
    EXPECT_EQ(local_end->call, second);
}

TEST(sip, direct_udp_transport_parameter_accepts_case_variants) {
    SipEndpoint caller("127.0.0.1"), callee("127.0.0.1");
    const auto base = callee.uri().substr(0, callee.uri().find(';'));
    for (const auto* parameter : {";transport=UDP", ";Transport=udp"}) {
        const auto id = caller.invite(base + parameter, pcmu_sdp(10000));
        const auto incoming = callee.wait_event(2s);
        ASSERT_TRUE(incoming);
        ASSERT_EQ(incoming->type, SipEventType::incoming);
        callee.reject(incoming->call);
        const auto ended = caller.wait_event(2s);
        ASSERT_TRUE(ended);
        EXPECT_EQ(ended->call, id);
        EXPECT_EQ(ended->status, 486);
        ASSERT_TRUE(callee.wait_event(2s));
    }
    EXPECT_THROW((void)caller.invite(base + ";transport=TCP", pcmu_sdp(10000)), std::invalid_argument);
}

TEST(sip, invalid_arguments_and_calls_do_not_start_network_work) {
    EXPECT_THROW(SipEndpoint("bad:address", 0), std::invalid_argument);
    SipEndpoint endpoint("127.0.0.1");
    EXPECT_THROW((void)endpoint.invite("nonsense", pcmu_sdp(10000)), std::invalid_argument);
    EXPECT_THROW((void)endpoint.invite(endpoint.uri(), ""), std::invalid_argument);
    EXPECT_THROW(endpoint.answer(999, pcmu_sdp(10000)), std::logic_error);
    EXPECT_THROW(endpoint.reject(999, 200), std::invalid_argument);
    EXPECT_FALSE(endpoint.wait_event(0ms));
}
} // namespace
