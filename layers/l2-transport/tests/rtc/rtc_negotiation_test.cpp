#include "transport/rtc.hpp"

#include <gtest/gtest.h>
#include <rtc/rtc.hpp>
#include <chrono>
#include <future>
#include <string_view>

namespace {
using namespace std::chrono_literals;
using namespace meili::transport;
constexpr auto mid_uri = "urn:ietf:params:rtp-hdrext:sdes:mid";

RtcBytes rtp(int pt, std::uint16_t seq, std::uint32_t source, std::string_view mid = {}, bool two_byte = false) {
    RtcBytes data{std::byte{0x80}, std::byte(pt), std::byte(seq >> 8), std::byte(seq),
                  std::byte{0}, std::byte{0}, std::byte{0}, std::byte(seq),
                  std::byte(source >> 24), std::byte(source >> 16), std::byte(source >> 8), std::byte(source)};
    if (!mid.empty()) {
        data[0] = std::byte{0x90};
        data.insert(data.end(), {two_byte ? std::byte{0x10} : std::byte{0xbe},
                                 two_byte ? std::byte{0} : std::byte{0xde}, std::byte{0}, std::byte{0}});
        if (two_byte) {
            data.push_back(std::byte{1});
            data.push_back(std::byte(mid.size()));
        } else {
            data.push_back(std::byte(0x10 | (mid.size() - 1)));
        }
        for (char c : mid) data.push_back(std::byte(c));
        while (data.size() % 4) data.push_back(std::byte{0});
        data[15] = std::byte((data.size() - 16) / 4);
    }
    data.push_back(std::byte{0x3f});
    return data;
}

// A native peer keeps its SSRCs out of SDP. The SSRC first appears on the wire.
void check_bundle(bool native_offers, std::string previous_video_codec = {}) {
    std::promise<void> gathered, audio_ready, video_ready;
    rtc::Configuration cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.disableAutoNegotiation = true;
    rtc::PeerConnection native(cfg);
    native.onGatheringStateChange([&](auto state) {
        if (state == rtc::PeerConnection::GatheringState::Complete) gathered.set_value();
    });
    rtc::Description::Audio audio("audio", rtc::Description::Direction::SendOnly);
    rtc::Description::Video video("video", rtc::Description::Direction::SendOnly);
    const int apt = native_offers ? 109 : 111;
    const int vpt = native_offers ? 110 : 97;
    audio.addOpusCodec(apt);
    video.addVP8Codec(vpt);
    audio.addExtMap({1, mid_uri});
    video.addExtMap({1, mid_uri});
    std::shared_ptr<rtc::Track> stopped_track;
    if (!previous_video_codec.empty()) {
        rtc::Description::Video previous("previous-video", rtc::Description::Direction::Inactive);
        previous.addVideoCodec(98, previous_video_codec);
        stopped_track = native.addTrack(std::move(previous));
    }
    auto at = native.addTrack(std::move(audio));
    auto vt = native.addTrack(std::move(video));
    at->onOpen([&] { audio_ready.set_value(); });
    vt->onOpen([&] { video_ready.set_value(); });

    RtcPeer dest("127.0.0.1");
    if (!native_offers) {
        dest.add_send_track(RtcMedia::opus_audio, 300);
        dest.add_send_track(RtcMedia::vp8_video, 400);
        native.setRemoteDescription(rtc::Description(dest.offer(5s), rtc::Description::Type::Offer));
    }
    native.setLocalDescription(native_offers ? rtc::Description::Type::Offer : rtc::Description::Type::Answer);
    ASSERT_EQ(gathered.get_future().wait_for(5s), std::future_status::ready);
    const std::string remote(*native.localDescription());
    ASSERT_EQ(remote.find("a=ssrc:"), std::string::npos);
    if (native_offers) {
        auto answer = dest.answer(remote, 5s);
        ASSERT_NE(answer.find(mid_uri), std::string::npos);
        native.setRemoteDescription(rtc::Description(answer, rtc::Description::Type::Answer));
    } else {
        dest.apply_answer(remote);
    }
    ASSERT_EQ(audio_ready.get_future().wait_for(5s), std::future_status::ready);
    ASSERT_EQ(video_ready.get_future().wait_for(5s), std::future_status::ready);
    dest.wait_track(RtcMedia::opus_audio, 5s);
    dest.wait_track(RtcMedia::vp8_video, 5s);

    // Interleave sources, then omit MID after initial association. Use both
    // RFC 8285 element encodings. Packet bytes must survive the hand-off.
    EXPECT_EQ(dest.payload_type(RtcMedia::opus_audio), apt);
    EXPECT_EQ(dest.payload_type(RtcMedia::vp8_video), vpt);
    // An explicit MID naming the wrong track cannot be rescued by a unique PT.
    at->send(rtp(apt, 0, 222, "video"));
    for (std::uint16_t seq : {1, 2}) {
        auto a = rtp(apt, seq, 222, seq == 1 ? "audio" : "");
        auto v = rtp(vpt, seq, 333, seq == 1 ? "video" : "", true);
        vt->send(v);
        at->send(a);
        ASSERT_EQ(dest.receive_rtp(RtcMedia::opus_audio, 2s), a);
        ASSERT_EQ(dest.receive_rtp(RtcMedia::vp8_video, 2s), v);
    }
}
TEST(rtc, bundled_mid_routes_unannounced_sources_from_an_offerer) { check_bundle(true); }
TEST(rtc, bundled_mid_routes_unannounced_sources_from_an_answerer) { check_bundle(false); }
TEST(rtc, inactive_video_does_not_end_another_video_section) {
    check_bundle(true, "AV1");
    check_bundle(true, "VP8");
}

enum class VideoSection { inactive, rejected, inactive_av1 };

void check_disabled_video(VideoSection mode, bool disable_in_offer = false) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_data_channel("events");
    a.add_send_track(RtcMedia::opus_audio, 210);
    a.add_send_track(RtcMedia::vp8_video, 211);
    auto disable = [mode](rtc::Description& description) {
      for (int i = 0; i < description.mediaCount(); ++i) {
        auto entry = description.media(i);
        auto* media = std::get_if<rtc::Description::Media*>(&entry);
        if (media && (*media)->type() == "video") {
            (*media)->setDirection(rtc::Description::Direction::Inactive);
            if (mode == VideoSection::rejected) (*media)->markRemoved();
            if (mode == VideoSection::inactive_av1) (*media)->rtpMap(97)->format = "AV1";
        }
      }
    };
    auto offer = rtc::Description(a.offer(5s), rtc::Description::Type::Offer);
    if (disable_in_offer) disable(offer);
    auto answer = rtc::Description(b.answer(std::string(offer), 5s), rtc::Description::Type::Answer);
    if (!disable_in_offer) disable(answer);
    a.apply_answer(std::string(answer));
    a.wait_track(RtcMedia::opus_audio, 5s);
    b.wait_track(RtcMedia::opus_audio, 5s);
    auto packet = rtp(111, 1, 210);
    a.send_rtp(RtcMedia::opus_audio, packet);
    EXPECT_EQ(b.receive_rtp(RtcMedia::opus_audio, 2s), packet);
    a.wait_data_channel(5s);
    b.wait_data_channel(5s);
    a.send(std::string("audio only"));
    EXPECT_EQ(b.receive(2s), RtcMessage(std::string("audio only")));
    EXPECT_THROW(a.wait_track(RtcMedia::vp8_video, 100ms), std::logic_error);
    EXPECT_THROW(a.send_rtp(RtcMedia::vp8_video, rtp(97, 1, 211)), std::logic_error);
    EXPECT_EQ(a.receive_rtp(RtcMedia::vp8_video, 0ms), std::nullopt);
    if (disable_in_offer) {
        EXPECT_THROW(b.wait_track(RtcMedia::vp8_video, 100ms), std::logic_error);
        EXPECT_EQ(b.receive_rtp(RtcMedia::vp8_video, 0ms), std::nullopt);
    }
}
TEST(rtc, inactive_video_answer_preserves_audio_and_data) { check_disabled_video(VideoSection::inactive); }
TEST(rtc, rejected_video_answer_preserves_audio_and_data) { check_disabled_video(VideoSection::rejected); }
TEST(rtc, inactive_video_offer_preserves_audio_and_data) { check_disabled_video(VideoSection::inactive, true); }
TEST(rtc, disabled_video_offer_preserves_audio_and_data) { check_disabled_video(VideoSection::rejected, true); }
TEST(rtc, inactive_unconfigured_codec_preserves_audio_and_data) {
    check_disabled_video(VideoSection::inactive_av1, true);
}
TEST(rtc, answer_can_omit_the_optional_mid_extension) {
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1");
    caller.add_send_track(RtcMedia::opus_audio, 123);
    callee.add_send_track(RtcMedia::opus_audio, 456);
    auto answer = rtc::Description(callee.answer(caller.offer(5s), 5s), rtc::Description::Type::Answer);
    auto* media = std::get<rtc::Description::Media*>(answer.media(0));
    media->removeExtMap(1);
    caller.apply_answer(std::string(answer));
    caller.wait_track(RtcMedia::opus_audio, 5s);
    callee.wait_track(RtcMedia::opus_audio, 5s);
    auto packet = rtp(111, 1, 456);
    callee.send_rtp(RtcMedia::opus_audio, packet);
    EXPECT_EQ(caller.receive_rtp(RtcMedia::opus_audio, 2s), packet);
}
} // namespace
