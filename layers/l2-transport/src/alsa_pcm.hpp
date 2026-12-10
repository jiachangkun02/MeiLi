#pragma once

#include <alsa/asoundlib.h>

#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace meili::transport::detail {

// Owns the negotiated PCM handle and preserves the first ALSA failure after release.
class AlsaPcm {
public:
    AlsaPcm(const std::string& device, snd_pcm_stream_t direction, bool nonblocking = false)
        : playback_(direction == SND_PCM_STREAM_PLAYBACK), nonblocking_(nonblocking) {
        if (device.find('\0') != std::string::npos)
            throw std::invalid_argument("ALSA device name contains a null byte");

        snd_pcm_t* opened = nullptr;
        const int status = snd_pcm_open(&opened, device.c_str(), direction, nonblocking ? SND_PCM_NONBLOCK : 0);
        if (status < 0) fail(status, playback_ ? "open ALSA playback" : "open ALSA capture");
        pcm_ = opened;
        const int configured = snd_pcm_set_params(pcm_, SND_PCM_FORMAT_S16, SND_PCM_ACCESS_RW_INTERLEAVED,
                                                  1, 48000, 0, 50000);
        if (configured < 0)
            fail(configured, playback_ ? "configure ALSA playback" : "configure ALSA capture");
    }

    AlsaPcm(const AlsaPcm&) = delete;
    AlsaPcm& operator=(const AlsaPcm&) = delete;
    ~AlsaPcm() { discard(); }

    bool nonblocking() const noexcept { return nonblocking_; }

    snd_pcm_t* get() const {
        if (error_) throw std::system_error(error_, std::generic_category(), operation_);
        return pcm_;
    }

    void close() {
        if (!get()) return;
        const int status = snd_pcm_close(std::exchange(pcm_, nullptr));
        if (status < 0) fail(status, playback_ ? "close ALSA playback" : "close ALSA capture");
    }

    [[noreturn]] void fail(int status, const char* operation) {
        error_ = -status;
        operation_ = operation;
        discard();
        throw std::system_error(error_, std::generic_category(), operation_);
    }

private:
    void discard() noexcept {
        if (!pcm_) return;
        if (playback_) snd_pcm_drop(pcm_);
        snd_pcm_close(std::exchange(pcm_, nullptr));
    }

    const bool playback_;
    const bool nonblocking_;
    snd_pcm_t* pcm_ = nullptr;
    int error_ = 0;
    const char* operation_ = "";
};

}  // namespace meili::transport::detail
