#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace meili::transport {

using RtcBytes = std::vector<std::byte>;
using RtcMessage = std::variant<std::string, RtcBytes>;
enum class RtcMedia { opus_audio, h264_video, vp8_video };

// Single-negotiation WebRTC peer. Signaling is supplied by the application.
// Calls waiting for the network are bounded. Keep the handle alive across calls.
class RtcPeer {
public:
    // An optional numeric local address restricts ICE host candidate gathering.
    explicit RtcPeer(std::string bind_address = {});
    ~RtcPeer();
    RtcPeer(const RtcPeer&) = delete;
    RtcPeer& operator=(const RtcPeer&) = delete;

    // Configure the offering peer before offer(). The answering peer receives
    // the data channel automatically. Configure the same codec on both peers
    // before negotiation to send RTP in both directions.
    void add_data_channel(const std::string& label);
    void add_send_track(RtcMedia media, std::uint32_t ssrc);

    // SDP includes the gathered ICE candidates. Transfer it verbatim.
    // An inactive or rejected media section ends only the corresponding track.
    std::string offer(std::chrono::milliseconds timeout);
    std::string answer(const std::string& offer_sdp, std::chrono::milliseconds timeout);
    void apply_answer(const std::string& answer_sdp);

    void wait_data_channel(std::chrono::milliseconds timeout);
    void wait_track(RtcMedia media, std::chrono::milliseconds timeout);
    void send(const RtcMessage& message);
    std::optional<RtcMessage> receive(std::chrono::milliseconds timeout);

    // Complete RTP packets, including their header. The payload type is
    // negotiated in SDP. Local offers use Opus 111, H.264 96 and VP8 97.
    int payload_type(RtcMedia media) const;
    void send_rtp(RtcMedia media, const RtcBytes& packet);
    std::optional<RtcBytes> receive_rtp(RtcMedia media, std::chrono::milliseconds timeout);
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace meili::transport
