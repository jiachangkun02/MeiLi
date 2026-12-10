#include "transport/alsa_capture.hpp"

#include "../alsa_pcm.hpp"

#include <cerrno>

namespace meili::transport {

AlsaCapture::AlsaCapture(const std::string& device)
    : device_(std::make_unique<detail::AlsaPcm>(device, SND_PCM_STREAM_CAPTURE)) {}

AlsaCapture::~AlsaCapture() = default;

std::size_t AlsaCapture::read(std::span<std::int16_t> destination) {
    auto* pcm = device_->get();
    if (!pcm) throw std::logic_error("ALSA capture is closed");
    if (destination.empty()) return 0;
    snd_pcm_sframes_t count;
    do {
        count = snd_pcm_readi(pcm, destination.data(), destination.size());
    } while (count == -EINTR);
    if (count < 0) device_->fail(static_cast<int>(count), "read ALSA capture");
    if (count == 0) device_->fail(-EIO, "ALSA capture read made no progress");
    return static_cast<std::size_t>(count);
}

void AlsaCapture::close() { device_->close(); }

}  // namespace meili::transport
