#include "transport/alsa_capture.hpp"

#include "../alsa_pcm.hpp"

#include <cerrno>

namespace meili::transport {

AlsaCapture::AlsaCapture(const std::string& device)
    : AlsaCapture(device, Mode::blocking) {}

AlsaCapture::AlsaCapture(const std::string& device, Mode mode)
    : device_(std::make_unique<detail::AlsaPcm>(device, SND_PCM_STREAM_CAPTURE, mode == Mode::nonblocking)) {}

AlsaCapture::~AlsaCapture() = default;

std::size_t AlsaCapture::read(std::span<std::int16_t> destination) {
    return read_transfer(destination, Mode::blocking);
}

std::size_t AlsaCapture::try_read(std::span<std::int16_t> destination) {
    return read_transfer(destination, Mode::nonblocking);
}

std::size_t AlsaCapture::read_transfer(std::span<std::int16_t> destination, Mode mode) {
    auto* pcm = device_->get();
    if (!pcm) throw std::logic_error("ALSA capture is closed");
    const bool nonblocking = mode == Mode::nonblocking;
    if (nonblocking != device_->nonblocking()) throw std::logic_error("ALSA capture read mode mismatch");
    if (destination.empty()) return 0;
    snd_pcm_sframes_t count;
    do {
        count = snd_pcm_readi(pcm, destination.data(), destination.size());
    } while (count == -EINTR && !nonblocking);
    if (nonblocking && (count == -EAGAIN || count == -EINTR || count == 0)) return 0;
    if (count < 0) device_->fail(static_cast<int>(count), "read ALSA capture");
    if (count == 0) device_->fail(-EIO, "ALSA capture read made no progress");
    return static_cast<std::size_t>(count);
}

void AlsaCapture::close() { device_->close(); }

}  // namespace meili::transport
