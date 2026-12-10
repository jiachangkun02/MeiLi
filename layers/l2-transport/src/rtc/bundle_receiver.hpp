#pragma once

#include <rtc/mediahandler.hpp>
#include <rtc/rtcpreceivingsession.hpp>
#include <functional>
#include <mutex>

namespace meili::transport::detail {

inline constexpr auto mid_uri = "urn:ietf:params:rtp-hdrext:sdes:mid";

struct ReceiveRoute {
    std::string mid;
    int mid_extension;
    int payload_type;
    std::vector<std::uint32_t> announced;
    std::optional<std::uint32_t> learned;
    std::shared_ptr<rtc::RtcpReceivingSession> rtcp;
    std::function<void(rtc::binary)> deliver;
};

// libdatachannel 0.24 indexes bundled tracks by SDP SSRC. Its peer-level
// handler runs after SRTP authentication and before that native lookup.
class BundleReceiver final : public rtc::MediaHandler {
public:
    explicit BundleReceiver(std::vector<ReceiveRoute> routes) : routes_(std::move(routes)) {}
    void incoming(rtc::message_vector& messages, const rtc::message_callback& send) override;
private:
    std::mutex mutex_;
    std::vector<ReceiveRoute> routes_;
};

} // namespace meili::transport::detail
