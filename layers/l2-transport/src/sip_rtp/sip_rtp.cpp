#include "transport/sip_rtp.hpp"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <stdexcept>
#include <strings.h>
#include <system_error>
#include <re.h>

namespace meili::transport {
namespace {

using namespace std::chrono;
constexpr std::size_t max_samples = 1600; // 200 ms of PCMU at 8 kHz.

void check(int error, const char* operation) {
    if (error) throw std::system_error(error, std::generic_category(), operation);
}

bool unicast(in_addr address) {
    const auto host = ntohl(address.s_addr);
    return host != INADDR_ANY && host != INADDR_BROADCAST && !IN_MULTICAST(host);
}

in_addr parse_unicast(const std::string& ip) {
    in_addr address{};
    if (ip.find('\0') != std::string::npos || ::inet_pton(AF_INET, ip.c_str(), &address) != 1 ||
        !unicast(address))
        throw std::invalid_argument("expected a unicast IPv4 RTP address");
    return address;
}

struct Socket {
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    Socket() { if (fd < 0) check(errno, "create RTP socket"); }
    ~Socket() { ::close(fd); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
};

struct ReDeleter {
    void operator()(void* pointer) const noexcept { mem_deref(pointer); }
};

struct Description {
    std::unique_ptr<sdp_session, ReDeleter> session;
    sdp_media* audio = nullptr; // Owned by the session's media list.

    explicit Description(const sa& local) {
        sdp_session* raw = nullptr;
        check(sdp_session_alloc(&raw, &local), "allocate SDP");
        session.reset(raw);
        check(sdp_media_add(&audio, raw, "audio", sa_port(&local), "RTP/AVP"), "add SDP audio");
        check(sdp_format_add(nullptr, audio, false, "0", "PCMU", 8000, 1,
                             nullptr, nullptr, nullptr, false, nullptr), "add SDP PCMU");
    }

    std::string encode(bool offer) {
        mbuf* raw = nullptr;
        check(sdp_encode(&raw, session.get(), offer), "encode SDP");
        std::unique_ptr<mbuf, ReDeleter> buffer(raw);
        return {reinterpret_cast<const char*>(mbuf_buf(raw)), mbuf_get_left(raw)};
    }

    sockaddr_in decode(const std::string& text, bool offer) {
        if (text.empty() || text.size() > 65535 || text.find('\0') != std::string::npos)
            throw std::invalid_argument("invalid SDP size or embedded NUL");
        std::unique_ptr<mbuf, ReDeleter> buf(mbuf_alloc(text.size()));
        if (!buf) throw std::bad_alloc();
        check(mbuf_write_mem(buf.get(), reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), "copy SDP");
        buf->pos = 0;
        if (sdp_decode(session.get(), buf.get(), offer)) throw std::invalid_argument("invalid SDP");
        const auto* fmt = sdp_media_rformat(audio, nullptr);
        const auto* addr = sdp_media_raddr(audio);
        if (!fmt || fmt->pt != 0 ||
            (fmt->name && (::strcasecmp(fmt->name, "PCMU") || fmt->srate != 8000 || fmt->ch != 1)) ||
            sdp_media_dir(audio) != SDP_SENDRECV || sa_af(addr) != AF_INET || !sa_isset(addr, SA_ALL) ||
            !unicast(addr->u.in.sin_addr))
            throw std::invalid_argument("expected active unicast IPv4 RTP/AVP PCMU/8000/1 sendrecv media");
        return addr->u.in;
    }
};

} // namespace

struct PcmuRtpPort::Impl {
    Socket udp;
    sa local{};
    std::unique_ptr<Description> pending;
    std::optional<sockaddr_in> destination;
    std::optional<in_addr> expected_source;
    std::uint16_t sequence = rand_u16();
    std::uint32_t timestamp = rand_u32();
    std::uint32_t ssrc = rand_u32();

};

PcmuRtpPort::PcmuRtpPort(const std::string& ip, std::uint16_t port) : impl_(std::make_unique<Impl>()) {
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(port);
    local.sin_addr = parse_unicast(ip);
    if (::bind(impl_->udp.fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) < 0)
        check(errno, "bind RTP socket");
    socklen_t size = sizeof(local);
    if (::getsockname(impl_->udp.fd, reinterpret_cast<sockaddr*>(&local), &size) < 0)
        check(errno, "read local RTP port");
    sa_set_in(&impl_->local, ntohl(local.sin_addr.s_addr), ntohs(local.sin_port));
}

PcmuRtpPort::PcmuRtpPort(const std::string& ip, std::uint16_t port, const std::string& source_ip)
    : PcmuRtpPort(ip, port) {
    impl_->expected_source = parse_unicast(source_ip);
}

PcmuRtpPort::~PcmuRtpPort() = default;
std::uint16_t PcmuRtpPort::port() const noexcept { return sa_port(&impl_->local); }

std::string PcmuRtpPort::offer() {
    if (impl_->pending || impl_->destination) throw std::logic_error("RTP offer already started");
    auto draft = std::make_unique<Description>(impl_->local);
    auto offer_sdp = draft->encode(true);
    impl_->pending = std::move(draft);
    return offer_sdp;
}

std::string PcmuRtpPort::answer(const std::string& remote_offer) {
    if (impl_->pending || impl_->destination) throw std::logic_error("RTP port already negotiating or connected");
    Description draft(impl_->local);
    const auto peer = draft.decode(remote_offer, true);
    auto reply = draft.encode(false);
    impl_->destination = peer;
    return reply;
}

void PcmuRtpPort::apply_answer(const std::string& remote_answer) {
    if (!impl_->pending) throw std::logic_error("RTP answer needs a pending offer");
    auto draft = std::move(impl_->pending);
    impl_->destination = draft->decode(remote_answer, false);
}

void PcmuRtpPort::send(std::span<const std::uint8_t> pcmu, bool marker) {
    if (!impl_->destination) throw std::logic_error("RTP media not negotiated");
    if (pcmu.empty() || pcmu.size() > max_samples) throw std::invalid_argument("invalid PCMU payload size");
    std::array<std::uint8_t, RTP_HEADER_SIZE + max_samples> bytes;
    mbuf buf{bytes.data(), bytes.size(), 0, 0};
    rtp_header hdr{};
    hdr.ver = RTP_VERSION;
    hdr.seq = impl_->sequence;
    hdr.ts = impl_->timestamp;
    hdr.ssrc = impl_->ssrc;
    hdr.m = marker;
    check(rtp_hdr_encode(&buf, &hdr), "encode RTP header");
    check(mbuf_write_mem(&buf, pcmu.data(), pcmu.size()), "write PCMU payload");
    const auto& destination = *impl_->destination;
    const auto sent = ::sendto(impl_->udp.fd, bytes.data(), buf.end, 0,
                               reinterpret_cast<const sockaddr*>(&destination), sizeof(destination));
    if (sent < 0) check(errno, "send RTP packet");
    ++impl_->sequence;
    impl_->timestamp += static_cast<std::uint32_t>(pcmu.size());
}

std::optional<PcmuRtpPacket> PcmuRtpPort::receive(std::chrono::milliseconds timeout) {
    if (!impl_->destination) throw std::logic_error("RTP media not negotiated");
    if (timeout.count() < 0 || timeout.count() > INT_MAX) throw std::invalid_argument("invalid RTP timeout");
    const auto deadline = steady_clock::now() + timeout;
    pollfd descriptor{impl_->udp.fd, POLLIN, 0};
    // Account for extensions and padding separately from the accepted audio payload.
    std::array<std::uint8_t, 65536> bytes;
    do {
        const auto remaining = std::max(ceil<milliseconds>(deadline - steady_clock::now()), milliseconds::zero());
        const int ready = ::poll(&descriptor, 1, static_cast<int>(remaining.count()));
        if (ready == 0) return std::nullopt;
        if (ready < 0) {
            if (errno == EINTR) continue;
            check(errno, "wait for RTP packet");
        }
        sockaddr_in source{};
        socklen_t size = sizeof(source);
        const auto n = ::recvfrom(impl_->udp.fd, bytes.data(), bytes.size(), 0,
                                  reinterpret_cast<sockaddr*>(&source), &size);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            check(errno, "receive RTP packet");
        }
        const auto expected = impl_->expected_source.value_or(impl_->destination->sin_addr);
        if (source.sin_addr.s_addr != expected.s_addr) continue;
        mbuf buf{bytes.data(), bytes.size(), 0, static_cast<std::size_t>(n)};
        rtp_header hdr{};
        if (rtp_hdr_decode(&hdr, &buf) || hdr.ver != RTP_VERSION || hdr.pt != 0) continue;
        if (hdr.pad) {
            const auto pad = bytes[buf.end - 1];
            if (!pad || pad > mbuf_get_left(&buf)) continue;
            buf.end -= pad;
        }
        if (buf.end <= buf.pos || buf.end - buf.pos > max_samples) continue;
        return PcmuRtpPacket{hdr.seq, hdr.ts, hdr.ssrc, hdr.m, {bytes.data() + buf.pos, bytes.data() + buf.end}};
    } while (steady_clock::now() < deadline);
    return std::nullopt;
}
} // namespace meili::transport
