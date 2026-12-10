#include "transport/rtc.hpp"

#include <gtest/gtest.h>
#include "rtc_wait_observer.hpp"
#include <array>
#include <chrono>
#include <future>
#include <stdexcept>

namespace {
using namespace meili::transport;
using namespace std::chrono_literals;

void negotiate(RtcPeer& caller, RtcPeer& callee) {
    auto offer = caller.offer(5s);
    ASSERT_NE(offer.find(" typ host"), std::string::npos);
    ASSERT_NE(offer.find("a=fingerprint:"), std::string::npos);
    const auto answer = callee.answer(offer, 5s);
    caller.apply_answer(answer);
}

RtcBytes packet(unsigned pt, std::uint32_t ssrc) {
    return {std::byte{0x80}, std::byte(pt | 0x80), std::byte{0}, std::byte{1},
            std::byte{0}, std::byte{0}, std::byte{3}, std::byte{4},
            std::byte(ssrc >> 24), std::byte(ssrc >> 16), std::byte(ssrc >> 8), std::byte(ssrc),
            std::byte{0}, std::byte{0xf8}, std::byte{0xff}};
}

// The latch is signaled under the receive mutex just before the empty queue wait.
void expect_close_wakes_reader(RtcPeer& reader, RtcPeer& closer) {
    std::latch waiting(1);
    auto pending = std::async(std::launch::async, [&] {
        testing_detail::receive_waiting = &waiting;
        return reader.receive(6s);
    });
    waiting.wait();
    closer.close();
    ASSERT_EQ(pending.wait_for(1500ms), std::future_status::ready);
    EXPECT_EQ(pending.get(), std::nullopt);
}

TEST(rtc, reliable_channel_delivers_typed_messages_both_ways_and_closes) {
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1");
    caller.add_data_channel("events");
    negotiate(caller, callee);
    caller.wait_data_channel(5s);
    callee.wait_data_channel(5s);
    for (const auto& msg : std::array<RtcMessage, 4>{std::string("voice"), RtcBytes{std::byte{0}, std::byte{255}}, std::string{}, RtcBytes{}}) {
        caller.send(msg);
        EXPECT_EQ(callee.receive(3s), msg);
        callee.send(msg);
        EXPECT_EQ(caller.receive(3s), msg);
    }
    EXPECT_THROW(caller.send(RtcBytes(65537)), std::length_error);
    caller.send(std::string("still open"));
    EXPECT_EQ(callee.receive(3s), RtcMessage(std::string("still open")));
    expect_close_wakes_reader(callee, caller);
    EXPECT_THROW(caller.send(std::string("late")), std::exception);
    caller.close();
}

TEST(rtc, audio_in_both_directions_and_video_share_the_connection) {
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1");
    caller.add_send_track(RtcMedia::opus_audio, 101);
    callee.add_send_track(RtcMedia::opus_audio, 202);
    caller.add_send_track(RtcMedia::h264_video, 303);
    caller.add_data_channel("events");
    negotiate(caller, callee);
    caller.wait_data_channel(5s);
    for (auto kind : {RtcMedia::opus_audio, RtcMedia::h264_video}) {
        caller.wait_track(kind, 5s);
        callee.wait_track(kind, 5s);
    }
    auto audio = packet(111, 101);
    auto reply = packet(111, 202);
    auto video = packet(96, 303);
    caller.send_rtp(RtcMedia::opus_audio, audio);
    callee.send_rtp(RtcMedia::opus_audio, reply);
    caller.send_rtp(RtcMedia::h264_video, video);
    EXPECT_EQ(callee.receive_rtp(RtcMedia::opus_audio, 3s), audio);
    EXPECT_EQ(caller.receive_rtp(RtcMedia::opus_audio, 3s), reply);
    EXPECT_EQ(callee.receive_rtp(RtcMedia::h264_video, 3s), video);
    EXPECT_THROW(callee.send_rtp(RtcMedia::h264_video, video), std::logic_error);
}

TEST(rtc, vp8_validates_rtp_before_a_valid_packet_is_delivered) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_send_track(RtcMedia::vp8_video, 401);
    negotiate(a, b);
    a.wait_track(RtcMedia::vp8_video, 5s);
    b.wait_track(RtcMedia::vp8_video, 5s);
    auto valid = packet(a.payload_type(RtcMedia::vp8_video), 401);
    auto wrong_pt = packet(111, 401);
    EXPECT_THROW(a.send_rtp(RtcMedia::vp8_video, wrong_pt), std::invalid_argument);
    EXPECT_THROW(a.send_rtp(RtcMedia::vp8_video, packet(97, 402)), std::invalid_argument);
    auto short_extension = valid;
    short_extension[0] |= std::byte{0x10};
    EXPECT_THROW(a.send_rtp(RtcMedia::vp8_video, short_extension), std::invalid_argument);
    a.send_rtp(RtcMedia::vp8_video, valid);
    EXPECT_EQ(b.receive_rtp(RtcMedia::vp8_video, 3s), valid);
}

TEST(rtc, answer_must_match_offered_media_sections) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_send_track(RtcMedia::opus_audio, 123);
    auto valid = b.answer(a.offer(3s), 3s);
    auto mismatched = valid;
    const auto mid = mismatched.find("a=mid:audio");
    ASSERT_NE(mid, std::string::npos);
    mismatched.replace(mid, 11, "a=mid:other");
    EXPECT_THROW(a.apply_answer(mismatched), std::invalid_argument);
    a.apply_answer(valid);
    a.wait_track(RtcMedia::opus_audio, 3s);
}

TEST(rtc, local_close_wakes_waiter_and_unconnected_calls_have_deadlines) {
    RtcPeer p("127.0.0.1");
    EXPECT_THROW(p.wait_data_channel(1ms), std::system_error);
    EXPECT_THROW(p.add_send_track(RtcMedia::opus_audio, 0), std::invalid_argument);
    expect_close_wakes_reader(p, p);
    EXPECT_THROW(p.offer(1s), std::logic_error);
}
} // namespace
