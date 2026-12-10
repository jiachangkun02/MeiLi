#include "bundle_receiver.hpp"

#include <algorithm>
#include <span>
#include <string_view>

namespace meili::transport::detail {
namespace {

struct Mid {
    int id = 0;
    std::string_view value;
};

// RTP fixed header, CSRC list, then an RFC 8285 extension block. All offsets
// are checked against the decrypted datagram before exposing an element.
std::optional<Mid> read_mid(std::span<const std::byte> packet, const std::vector<ReceiveRoute>& routes) {
    const auto u = [&](std::size_t n) { return std::to_integer<unsigned>(packet[n]); };
    if (packet.size() < 12 || (u(0) >> 6) != 2) return std::nullopt;
    std::size_t pos = 12 + 4 * (u(0) & 0xf);
    if (pos > packet.size()) return std::nullopt;
    if (!(u(0) & 0x10)) return Mid{};
    if (packet.size() - pos < 4) return std::nullopt;
    const auto profile = (u(pos) << 8) | u(pos+1);
    const auto length = 4 * ((u(pos+2) << 8) | u(pos+3));
    pos += 4;
    if (packet.size() - pos < length) return std::nullopt;
    const auto end = pos + length;
    const bool one_byte = profile == 0xbede;
    if (!one_byte && (profile & 0xfff0) != 0x1000) return Mid{};
    while (pos < end) {
        unsigned id = u(pos++);
        if (!id) continue;  // A padding byte in either format.
        unsigned n;
        if (one_byte) {
            n = (id & 15) + 1;
            id >>= 4;
            if (id == 15) break;
        } else {
            if (pos == end) return std::nullopt;
            n = u(pos++);
        }
        if (n > end - pos) return std::nullopt;
        if (std::any_of(routes.begin(), routes.end(), [id](const auto& r) {
                return r.mid_extension == static_cast<int>(id);
            })) {
            return Mid{static_cast<int>(id), {reinterpret_cast<const char*>(packet.data() + pos), n}};
        }
        pos += n;
    }
    return Mid{};
}
} // namespace

void BundleReceiver::incoming(rtc::message_vector& messages, const rtc::message_callback& send) {
    std::lock_guard lock(mutex_);
    std::erase_if(messages, [&](const auto& msg) {
        const auto ssrc = msg->stream;
        // Declared sources retain libdatachannel's normal RTP / compound RTCP handling.
        for (const auto& route : routes_)
            if (std::find(route.announced.begin(), route.announced.end(), ssrc) != route.announced.end())
                return false;

        auto known = std::find_if(routes_.begin(), routes_.end(), [ssrc](const auto& r) {
            return r.learned == ssrc;
        });
        if (msg->type == rtc::Message::Control) {
            // Feed a sender report for a dynamically learned source to the
            // same per-track RTCP session that consumed its RTP.
            if (known == routes_.end() || msg->size() < 2 || (*msg)[1] != std::byte{200}) return false;
            rtc::message_vector reports{msg};
            known->rtcp->incomingChain(reports, send);
            return true;
        }
        if (msg->type != rtc::Message::Binary) return false;
        const auto mid = read_mid(*msg, routes_);
        if (!mid) return true;
        const int pt = std::to_integer<unsigned>((*msg)[1]) & 0x7f;
        ReceiveRoute* target = nullptr;
        if (!mid->id && known != routes_.end()) {
            if (known->payload_type == pt) target = &*known;
        } else {
            for (auto& route : routes_) {
                if (route.payload_type != pt) continue;
                if (mid->id && (route.mid_extension != mid->id || route.mid != mid->value)) continue;
                if (target) return true; // An unseen SSRC with ambiguous PT needs a MID.
                target = &route;
            }
        }
        if (!target) return true;
        if (known != routes_.end() && &*known != target) known->learned.reset();
        target->learned = ssrc; // One current media source per negotiated track.
        rtc::message_vector packets{msg};
        target->rtcp->incomingChain(packets, send);
        for (auto& packet : packets) target->deliver(std::move(*packet));
        return true;
    });
}
} // namespace meili::transport::detail
