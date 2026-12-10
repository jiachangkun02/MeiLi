#include "transport/rtc.hpp"

#include "bundle_receiver.hpp"

#include <rtc/rtc.hpp>
#ifdef MEILI_RTC_TEST_WAITS
#include "rtc_wait_observer.hpp"
namespace meili::transport::testing_detail {
thread_local std::latch* receive_waiting = nullptr;
}
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <utility>

#if !RTC_ENABLE_MEDIA
#error "MEILI_ENABLE_WEBRTC needs libdatachannel built with media support"
#endif

namespace meili::transport {
namespace {
using namespace std::chrono_literals;
using Type = rtc::Description::Type;
using Direction = rtc::Description::Direction;
using Milliseconds = std::chrono::milliseconds;
constexpr std::size_t max_message = 64 * 1024;
constexpr std::size_t max_pending = 64;
constexpr size_t data_slot = 0;
struct Codec {
    RtcMedia kind;
    const char* name;
    const char* type;
    int rate;
    int pt;
};
constexpr std::array codecs{
    Codec{RtcMedia::opus_audio, "opus", "audio", 48000, 111},
    Codec{RtcMedia::h264_video, "h264", "video", 90000, 96},
    Codec{RtcMedia::vp8_video, "vp8", "video", 90000, 97}
};

size_t index(RtcMedia kind) {
    for (size_t i = 0; i < codecs.size(); ++i)
        if (codecs[i].kind == kind) return i + 1;
    throw std::invalid_argument("unknown RTC codec");
}
struct Slot {
    std::shared_ptr<rtc::Channel> channel;
    bool ready = false;
    bool ended = false;
    int pt = -1;
    std::uint32_t send_ssrc = 0;
    std::deque<RtcMessage> messages;
};
struct Shared {
    std::mutex mutex;
    std::condition_variable changed;
    std::array<Slot, codecs.size() + 1> slots;
    bool gathered = false;
    bool closed = false;
    std::string error;
};
using Weak = std::weak_ptr<Shared>;

template<class F> void update(const Weak& weak, F f) {
    if (auto s = weak.lock()) {
        {
            std::lock_guard lock(s->mutex);
            f(*s);
        }
        s->changed.notify_all();
    }
}
void check_timeout(Milliseconds timeout) {
    if (timeout < 0ms) throw std::invalid_argument("negative RTC timeout");
}
template<class F> void wait(Shared& s, std::unique_lock<std::mutex>& lock,
                            Milliseconds timeout, F ready) {
    check_timeout(timeout);
    if (!s.changed.wait_for(lock, timeout, [&] { return s.closed || !s.error.empty() || ready(); }))
        throw std::system_error(std::make_error_code(std::errc::timed_out), "RTC wait");
    if (!s.error.empty()) throw std::runtime_error(s.error);
}

void deliver(const Weak& weak, size_t i, RtcMessage message) {
    update(weak, [&](Shared& s) {
        auto& slot = s.slots[i];
        if (s.closed || slot.ended || !s.error.empty()) return;
        if (slot.messages.size() >= max_pending) {
            if (i == data_slot) {
                s.error = "RTC reliable receive queue overflow";
                return;
            }
            slot.messages.pop_front();
        }
        slot.messages.emplace_back(std::move(message));
    });
}

void attach(const std::shared_ptr<Shared>& shared, size_t i,
            const std::shared_ptr<rtc::Channel>& channel) {
    {
        std::lock_guard lock(shared->mutex);
        if (shared->closed || shared->slots[i].channel) throw std::logic_error("RTC slot unavailable");
        shared->slots[i].channel = channel;
    }
    Weak weak = shared;
    auto opened = [weak, i] { update(weak, [i](Shared& s) { s.slots[i].ready = true; }); };
    auto closed = [weak, i] { update(weak, [i](Shared& s) { s.slots[i].ended = true; }); };
    channel->onOpen(opened);
    channel->onClosed(closed);
    channel->onError([weak](std::string error) {
        update(weak, [&](Shared& s) { s.error = "RTC channel: " + error; });
    });
    channel->onMessage([weak, i](rtc::message_variant message) {
        std::visit([&](auto&& payload) { deliver(weak, i, std::move(payload)); }, std::move(message));
    });
    // Remote channels may arrive already open.
    if (channel->isOpen()) opened();
    if (channel->isClosed()) closed();
}

bool media_stopped(const rtc::Description::Entry& entry) {
    return entry.isRemoved() || entry.direction() == Direction::Inactive;
}

bool same_codec(const rtc::Description::Media& media, const Codec& codec, int pt) {
    const auto* map = media.rtpMap(pt);
    if (!map || media.type() != codec.type || map->clockRate != codec.rate) return false;
    std::string name = map->format;
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
    return name == codec.name;
}

void validate_rtp(const RtcBytes& packet, int pt, std::uint32_t ssrc) {
    auto u = [&](size_t p) { return std::to_integer<unsigned>(packet[p]); };
    if (packet.size() < 12 || (u(0) >> 6) != 2 || int(u(1) & 0x7f) != pt)
        throw std::invalid_argument("invalid RTP version, size or payload type");
    const auto source = (std::uint32_t(u(8)) << 24) | (u(9) << 16) | (u(10) << 8) | u(11);
    if (source != ssrc) throw std::invalid_argument("RTP SSRC differs from negotiated sender");
    size_t header = 12 + 4 * (u(0) & 15);
    if ((u(0) & 0x10) != 0) {
        if (packet.size() < header + 4) throw std::invalid_argument("short RTP extension");
        header += 4 + 4 * ((u(header + 2) << 8) | u(header + 3));
    }
    if (header > packet.size()) throw std::invalid_argument("short RTP header");
    if ((u(0) & 0x20) && (!u(packet.size() - 1) || u(packet.size() - 1) > packet.size() - header))
        throw std::invalid_argument("invalid RTP padding");
}
} // namespace

struct RtcPeer::Impl {
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    std::shared_ptr<rtc::PeerConnection> pc;
    std::mutex signaling;
    std::mutex sending;
    std::array<std::uint32_t, codecs.size() + 1> sources{};
    enum class Phase { initial, offering, answering, established };
    Phase phase = Phase::initial;
    bool has_data = false;
    std::array<std::shared_ptr<rtc::Track>, codecs.size() + 1> tracks{};


    explicit Impl(const std::string& bind_address) {
        rtc::Configuration config;
        if (!bind_address.empty()) config.bindAddress = bind_address;
        config.disableAutoNegotiation = true;
        config.maxMessageSize = max_message;
        pc = std::make_shared<rtc::PeerConnection>(std::move(config));
        Weak weak = shared;
        pc->onGatheringStateChange([weak](rtc::PeerConnection::GatheringState state) {
            if (state == rtc::PeerConnection::GatheringState::Complete)
                update(weak, [](Shared& s) { s.gathered = true; });
        });
        pc->onStateChange([weak](rtc::PeerConnection::State state) {
            using State = rtc::PeerConnection::State;
            update(weak, [state](Shared& s) {
                if (state == State::Failed && !s.closed) s.error = "RTC peer connection failed";
                if (state == State::Closed || state == State::Disconnected) s.closed = true;
            });
        });
        pc->onDataChannel([weak](std::shared_ptr<rtc::DataChannel> ch) {
            auto s = weak.lock();
            const auto r = ch->reliability();
            if (s && !r.unordered && !r.maxPacketLifeTime && !r.maxRetransmits) {
                try { attach(s, data_slot, ch); return; }
                catch (const std::logic_error&) { /* Extra or late incoming channel. */ }
            }
            ch->close();
        });
    }
    void require_phase(Phase expected) const {
        std::lock_guard lock(shared->mutex);
        if (phase != expected || shared->closed) throw std::logic_error("RTC signaling phase");
    }
    void add_track(size_t i, rtc::Description::Media description, int pt, std::uint32_t ssrc) {
        if (ssrc) description.addSSRC(ssrc, "meili", "meili", description.mid());
        auto track = pc->addTrack(std::move(description));
        tracks[i] = track;
        track->setMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
        {
            std::lock_guard lock(shared->mutex);
            shared->slots[i].pt = pt;
            shared->slots[i].send_ssrc = ssrc;
        }
        attach(shared, i, track);
    }
    void install_receiver(rtc::Description& remote) {
        unsigned media_lines = 0;
        std::vector<detail::ReceiveRoute> routes;
        for (int n = 0; n < remote.mediaCount(); ++n) {
            auto entry = remote.media(n);
            auto* ptr = std::get_if<rtc::Description::Media*>(&entry);
            if (!ptr) continue;
            ++media_lines;
            auto& media = **ptr;
            if (media_stopped(media) || media.direction() == Direction::RecvOnly) continue;
            for (size_t i = 1; i < tracks.size(); ++i) {
                auto& track = tracks[i];
                if (!track || media.mid() != track->mid()) continue;
                auto local = track->description();
                int mid_id = 0;
                const auto remote_ids = media.extIds();
                for (int id : local.extIds()) {
                    if (std::find(remote_ids.begin(), remote_ids.end(), id) == remote_ids.end()) continue;
                    auto* ext = media.extMap(id);
                    if (ext->uri == detail::mid_uri && local.extMap(id)->uri == detail::mid_uri &&
                        ext->direction != Direction::RecvOnly && ext->direction != Direction::Inactive)
                        mid_id = id;
                }
                auto recv = std::static_pointer_cast<rtc::RtcpReceivingSession>(track->getMediaHandler());
                routes.push_back({media.mid(), mid_id, shared->slots[i].pt, media.getSSRCs(), {},
                                  std::move(recv), [weak = Weak(shared), i](rtc::binary packet) {
                                      deliver(weak, i, std::move(packet));
                                  }});
            }
        }
        if (media_lines > 1 && !routes.empty())
            pc->setMediaHandler(std::make_shared<detail::BundleReceiver>(std::move(routes)));
    }
    std::string local(Type type, Milliseconds timeout) {
        pc->setLocalDescription(type);
        {
            std::unique_lock lock(shared->mutex);
            wait(*shared, lock, timeout, [&] { return shared->gathered; });
            if (shared->closed) throw std::logic_error("RTC closed while gathering");
        }
        auto sdp = pc->localDescription();
        if (!sdp || sdp->candidates().empty()) throw std::runtime_error("no local ICE candidate");
        return std::string(*sdp);
    }
    void ready(size_t i, Milliseconds timeout) const {
        std::unique_lock lock(shared->mutex);
        auto& slot = shared->slots[i];
        wait(*shared, lock, timeout, [&] { return slot.ready || slot.ended; });
        if (shared->closed || slot.ended) throw std::logic_error("closed RTC channel or track");
    }
    std::optional<RtcMessage> receive(size_t i, Milliseconds timeout) {
        std::unique_lock lock(shared->mutex);
        auto& slot = shared->slots[i];
#ifdef MEILI_RTC_TEST_WAITS
        if (testing_detail::receive_waiting && !shared->closed && !slot.ended && slot.messages.empty()) {
            std::exchange(testing_detail::receive_waiting, nullptr)->count_down();
        }
#endif
        wait(*shared, lock, timeout, [&] { return slot.ended || !slot.messages.empty(); });
        if (slot.messages.empty()) return {};
        auto msg = std::move(slot.messages.front());
        slot.messages.pop_front();
        return msg;
    }
    std::shared_ptr<rtc::Channel> writable(size_t i) {
        auto& slot = shared->slots[i];
        if (!shared->error.empty()) throw std::runtime_error(shared->error);
        if (shared->closed || slot.ended || !slot.ready || !slot.channel)
            throw std::logic_error("RTC channel or track is not open");
        return slot.channel;
    }
};

RtcPeer::RtcPeer(std::string address) : impl_(std::make_unique<Impl>(address)) {}
RtcPeer::~RtcPeer() { close(); }

void RtcPeer::add_data_channel(const std::string& label) {
    if (label.size() > 65535) throw std::invalid_argument("RTC label too long");
    std::lock_guard lock(impl_->signaling);
    impl_->require_phase(Impl::Phase::initial);
    if (impl_->has_data) throw std::logic_error("one data channel per peer");
    attach(impl_->shared, data_slot, impl_->pc->createDataChannel(label));
    impl_->has_data = true;
}
void RtcPeer::add_send_track(RtcMedia media, std::uint32_t ssrc) {
    if (!ssrc) throw std::invalid_argument("zero RTC SSRC");
    const size_t i = index(media);
    std::lock_guard lock(impl_->signaling);
    impl_->require_phase(Impl::Phase::initial);
    for (size_t j = 1; j < impl_->sources.size(); ++j)
        if (impl_->sources[j] && (std::string_view(codecs[j-1].type) == codecs[i-1].type || impl_->sources[j] == ssrc))
            throw std::invalid_argument("duplicate RTC media kind or SSRC");
    impl_->sources[i] = ssrc;
}

std::string RtcPeer::offer(Milliseconds timeout) {
    check_timeout(timeout);
    std::lock_guard lock(impl_->signaling);
    impl_->require_phase(Impl::Phase::initial);
    impl_->phase = Impl::Phase::offering;
    for (size_t i = 1; i < impl_->sources.size(); ++i) {
        if (!impl_->sources[i]) continue;
        const auto codec = codecs[i-1];
        if (codec.kind == RtcMedia::opus_audio) {
            rtc::Description::Audio audio("audio", Direction::SendRecv);
            audio.addOpusCodec(codec.pt);
            audio.addExtMap({1, detail::mid_uri});
            impl_->add_track(i, std::move(audio), codec.pt, impl_->sources[i]);
        } else {
            rtc::Description::Video video("video", Direction::SendRecv);
            video.addExtMap({1, detail::mid_uri});
            if (codec.kind == RtcMedia::h264_video) video.addH264Codec(codec.pt);
            else video.addVP8Codec(codec.pt);
            impl_->add_track(i, std::move(video), codec.pt, impl_->sources[i]);
        }
    }
    return impl_->local(Type::Offer, timeout);
}

std::string RtcPeer::answer(const std::string& sdp, Milliseconds timeout) {
    check_timeout(timeout);
    std::lock_guard lock(impl_->signaling);
    impl_->require_phase(Impl::Phase::initial);
    if (impl_->has_data) throw std::logic_error("the offering peer creates the data channel");
    rtc::Description remote(sdp, Type::Offer);
    impl_->phase = Impl::Phase::answering;
    std::array<bool, codecs.size() + 1> active{}, stopped{};
    for (int line = 0; line < remote.mediaCount(); ++line) {
        auto entry = remote.media(line);
        auto* ptr = std::get_if<rtc::Description::Media*>(&entry);
        if (!ptr) continue;
        auto& offered = **ptr;
        // A stopped m-line retains its MID in the answer but needs no local track.
        // Another m-line of the same media kind may still carry live traffic.
        if (media_stopped(offered)) {
            for (size_t i = 1; i < stopped.size(); ++i)
                if (offered.type() == codecs[i-1].type) stopped[i] = true;
            continue;
        }
        bool matched = false;
        for (size_t i = 1; i < active.size() && !matched; ++i) {
            const auto& codec = codecs[i-1];
            if (codec.kind == RtcMedia::h264_video && impl_->sources[index(RtcMedia::vp8_video)]) continue;
            if (codec.kind == RtcMedia::vp8_video && impl_->sources[index(RtcMedia::h264_video)]) continue;
            for (int pt : offered.payloadTypes()) {
                if (!same_codec(offered, codec, pt)) continue;
                if (active[i] || (codec.kind != RtcMedia::opus_audio &&
                    (active[index(RtcMedia::vp8_video)] || active[index(RtcMedia::h264_video)])))
                    throw std::invalid_argument("duplicate RTC media section");
                const auto dir = offered.direction();
                const bool transmit = impl_->sources[i] && dir != Direction::SendOnly;
                const bool receive = dir != Direction::RecvOnly;
                auto media = offered.reciprocate();
                media.clearSSRCs();
                for (int payload : offered.payloadTypes())
                    if (payload != pt) media.removeRtpMap(payload);
                Direction local_dir = receive ? Direction::RecvOnly : Direction::Inactive;
                if (transmit) local_dir = receive ? Direction::SendRecv : Direction::SendOnly;
                media.setDirection(local_dir);
                impl_->add_track(i, std::move(media), pt, transmit ? impl_->sources[i] : 0);
                if (local_dir == Direction::Inactive)
                    update(impl_->shared, [i](Shared& s) { s.slots[i].ended = true; s.slots[i].pt = -1; });
                active[i] = matched = true;
                break;
            }
        }
        if (!matched) throw std::invalid_argument("unsupported RTC media section");
    }
    for (size_t i = 1; i < active.size(); ++i) {
        if (active[i]) continue;
        if (stopped[i]) update(impl_->shared, [i](Shared& s) { s.slots[i].ended = true; });
        else if (impl_->sources[i]) throw std::invalid_argument("configured track missing from offer");
    }
    impl_->install_receiver(remote);
    impl_->pc->setRemoteDescription(std::move(remote));
    auto result = impl_->local(Type::Answer, timeout);
    impl_->phase = Impl::Phase::established;
    return result;
}

void RtcPeer::apply_answer(const std::string& sdp) {
    std::lock_guard lock(impl_->signaling);
    impl_->require_phase(Impl::Phase::offering);
    rtc::Description remote(sdp, Type::Answer);
    auto local = impl_->pc->localDescription();
    if (!local || remote.mediaCount() != local->mediaCount())
        throw std::invalid_argument("RTC answer differs from offered media sections");
    std::array<bool, codecs.size() + 1> stopped{}, no_sender{};
    for (int line = 0; line < remote.mediaCount(); ++line) {
        auto offered = local->media(line);
        auto accepted = remote.media(line);
        const auto* expected = std::visit([](auto* entry) -> rtc::Description::Entry* { return entry; }, offered);
        const auto* actual = std::visit([](auto* entry) -> rtc::Description::Entry* { return entry; }, accepted);
        if (actual->mid() != expected->mid() || actual->type() != expected->type())
            throw std::invalid_argument("RTC answer rejected or changed an offered media section");
        if (actual->type() == "application" && actual->isRemoved()) stopped[data_slot] = true;
        if (auto* media = std::get_if<rtc::Description::Media*>(&accepted)) {
            for (size_t i = 1; i < impl_->sources.size(); ++i) {
                const auto& codec = codecs[i-1];
                if (!impl_->sources[i] || actual->type() != codec.type) continue;
                stopped[i] = media_stopped(*actual);
                if (!stopped[i] && !same_codec(**media, codec, codec.pt))
                    throw std::invalid_argument("RTC answer rejected offered codec");
                no_sender[i] = stopped[i] || actual->direction() == Direction::SendOnly;
            }
        }
    }
    impl_->install_receiver(remote);
    {
        std::lock_guard state_lock(impl_->shared->mutex);
        for (size_t i = 0; i < stopped.size(); ++i) {
            auto& slot = impl_->shared->slots[i];
            if (no_sender[i]) slot.send_ssrc = 0;
            if (stopped[i]) {
                slot.ended = true;
                slot.pt = -1;
            }
        }
    }
    impl_->shared->changed.notify_all();
    impl_->pc->setRemoteDescription(std::move(remote));
    impl_->phase = Impl::Phase::established;
}

void RtcPeer::wait_data_channel(Milliseconds timeout) { impl_->ready(data_slot, timeout); }
void RtcPeer::wait_track(RtcMedia media, Milliseconds timeout) { impl_->ready(index(media), timeout); }

void RtcPeer::send(const RtcMessage& message) {
    const auto size = std::visit([](const auto& v) { return v.size(); }, message);
    if (size > max_message) throw std::length_error("RTC message exceeds 64 KiB");
    std::lock_guard send_lock(impl_->sending);
    std::shared_ptr<rtc::Channel> ch;
    {
        std::lock_guard lock(impl_->shared->mutex);
        ch = impl_->writable(data_slot);
    }
    if (size > ch->maxMessageSize()) throw std::length_error("RTC message exceeds remote limit");
    if (ch->bufferedAmount() >= max_pending * max_message)
        throw std::system_error(std::make_error_code(std::errc::no_buffer_space));
    std::visit([&](const auto& payload) { ch->send(payload); }, message);
}
std::optional<RtcMessage> RtcPeer::receive(Milliseconds timeout) {
    return impl_->receive(data_slot, timeout);
}

int RtcPeer::payload_type(RtcMedia media) const {
    std::lock_guard lock(impl_->shared->mutex);
    int pt = impl_->shared->slots[index(media)].pt;
    if (pt < 0) throw std::logic_error("RTC track not negotiated");
    return pt;
}
void RtcPeer::send_rtp(RtcMedia media, const RtcBytes& packet) {
    std::lock_guard send_lock(impl_->sending);
    std::shared_ptr<rtc::Channel> ch;
    {
        std::lock_guard lock(impl_->shared->mutex);
        auto i = index(media);
        ch = impl_->writable(i);
        const auto& slot = impl_->shared->slots[i];
        if (!slot.send_ssrc) throw std::logic_error("RTC track has no local sender");
        validate_rtp(packet, slot.pt, slot.send_ssrc);
    }
    if (packet.size() > ch->maxMessageSize()) throw std::length_error("RTP packet exceeds MTU");
    ch->send(packet);
}
std::optional<RtcBytes> RtcPeer::receive_rtp(RtcMedia media, Milliseconds timeout) {
    auto message = impl_->receive(index(media), timeout);
    if (!message) return {};
    return std::get<RtcBytes>(std::move(*message));
}
void RtcPeer::close() {
    {
        std::lock_guard lock(impl_->shared->mutex);
        impl_->shared->closed = true;
    }
    impl_->shared->changed.notify_all();
    impl_->pc->close();
}
} // namespace meili::transport
