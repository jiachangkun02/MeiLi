#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace meili::transport {
namespace detail { class AlsaPcm; }

// Blocking Linux playback. Use one thread at a time for the lifetime of this object.
// Input is 48 kHz mono signed 16-bit PCM in the host's native byte order.
class AlsaPlayback {
public:
    explicit AlsaPlayback(const std::string& device);
    ~AlsaPlayback();
    AlsaPlayback(const AlsaPlayback&) = delete;
    AlsaPlayback& operator=(const AlsaPlayback&) = delete;

    void write(std::span<const std::int16_t> samples);
    // Drain the device and release it. Repeating a successful finish is safe.
    // ALSA failures throw std::system_error. Destruction discards pending samples.
    void finish();

private:
    std::unique_ptr<detail::AlsaPcm> device_;
};

}  // namespace meili::transport
