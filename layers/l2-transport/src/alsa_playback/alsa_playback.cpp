#include "transport/alsa_playback.hpp"

#include "../alsa_pcm.hpp"

#include <cerrno>

namespace meili::transport {

AlsaPlayback::AlsaPlayback(const std::string& device)
    : device_(std::make_unique<detail::AlsaPcm>(device, SND_PCM_STREAM_PLAYBACK)) {}

AlsaPlayback::~AlsaPlayback() = default;

void AlsaPlayback::write(std::span<const std::int16_t> samples) {
    auto* pcm = device_->get();
    if (!pcm) throw std::logic_error("ALSA playback is finished");
    while (!samples.empty()) {
        const auto count = snd_pcm_writei(pcm, samples.data(), samples.size());
        if (count == -EINTR) continue;
        if (count < 0) device_->fail(static_cast<int>(count), "write ALSA playback");
        if (count == 0) device_->fail(-EIO, "ALSA playback write made no progress");
        samples = samples.subspan(static_cast<std::size_t>(count));
    }
}

void AlsaPlayback::finish() {
    auto* pcm = device_->get();
    if (!pcm) return;
    int status;
    do {
        status = snd_pcm_drain(pcm);
    } while (status == -EINTR);
    if (status < 0) device_->fail(status, "drain ALSA playback");
    device_->close();
}

}  // namespace meili::transport
