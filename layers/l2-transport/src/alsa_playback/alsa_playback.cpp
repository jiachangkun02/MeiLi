#include "transport/alsa_playback.hpp"

#include "../alsa_pcm.hpp"

#include <cerrno>
#include <algorithm>

namespace meili::transport {

AlsaPlayback::AlsaPlayback(const std::string& device)
    : AlsaPlayback(device, Mode::blocking) {}

AlsaPlayback::AlsaPlayback(const std::string& device, Mode mode)
    : device_(std::make_unique<detail::AlsaPcm>(device, SND_PCM_STREAM_PLAYBACK, mode == Mode::nonblocking)) {}

AlsaPlayback::~AlsaPlayback() = default;

void AlsaPlayback::write(std::span<const std::int16_t> samples) {
    auto* pcm = device_->get();
    if (!pcm) throw std::logic_error("ALSA playback is finished");
    if (device_->nonblocking()) throw std::logic_error("Use try_write on nonblocking playback");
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
    if (device_->nonblocking()) throw std::logic_error("Use try_finish on nonblocking playback");
    int status;
    do {
        status = snd_pcm_drain(pcm);
    } while (status == -EINTR);
    if (status < 0) device_->fail(status, "drain ALSA playback");
    device_->close();
}

std::size_t AlsaPlayback::try_write(std::span<const std::int16_t> samples) {
    auto* pcm = device_->get();
    if (!pcm || finishing_ || !device_->nonblocking()) throw std::logic_error("Playback cannot accept a nonblocking write");
    if (samples.empty()) return 0;
    const auto count = snd_pcm_writei(pcm, samples.data(), samples.size());
    if (count == -EAGAIN || count == -EINTR) return 0;
    if (count == -EPIPE) {
        // Playback underrun consumed the previous queue. Resume on the next write.
        const int status = snd_pcm_prepare(pcm);
        if (status < 0) device_->fail(status, "recover ALSA playback");
        played_before_prepare_ = submitted_;
        return 0;
    }
    if (count < 0) device_->fail(static_cast<int>(count), "write ALSA playback");
    submitted_ += static_cast<std::uint64_t>(count);
    return static_cast<std::size_t>(count);
}

std::uint64_t AlsaPlayback::played() {
    auto* pcm = device_->get();
    const auto state = snd_pcm_state(pcm);
    if (state == SND_PCM_STATE_PREPARED) return played_before_prepare_;
    if (state == SND_PCM_STATE_XRUN) return submitted_;
    snd_pcm_sframes_t delay = 0;
    int status;
    do { status = snd_pcm_delay(pcm, &delay); } while (status == -EINTR);
    if (status == -EPIPE) return submitted_;
    if (status < 0) device_->fail(status, "read ALSA playback delay");
    const auto pending = static_cast<std::uint64_t>(std::max<snd_pcm_sframes_t>(0, delay));
    return submitted_ - std::min(submitted_ - played_before_prepare_, pending);
}

bool AlsaPlayback::try_finish() {
    auto* pcm = device_->get();
    if (!pcm) return true;
    if (!device_->nonblocking()) throw std::logic_error("Use finish on blocking playback");
    finishing_ = true;
    if (submitted_ > played_before_prepare_ && snd_pcm_state(pcm) == SND_PCM_STATE_PREPARED) {
        const int status = snd_pcm_start(pcm);
        if (status < 0) device_->fail(status, "start short ALSA playback");
    }
    // Some PCM plugins block inside snd_pcm_drain even on a nonblocking handle.
    if (played() < submitted_) return false;
    stopped_at_ = submitted_;
    device_->close();
    return true;
}

std::uint64_t AlsaPlayback::stop() {
    if (!device_->nonblocking()) throw std::logic_error("Cannot measure a blocking playback");
    auto* pcm = device_->get();
    if (!pcm) return stopped_at_;
    stopped_at_ = played();
    const int status = snd_pcm_drop(pcm);
    if (status < 0) device_->fail(status, "drop ALSA playback");
    device_->close();
    return stopped_at_;
}

}  // namespace meili::transport
