#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace meili::transport {
namespace detail { class AlsaPcm; }

// Linux playback. Serialize all operations, including stop and destruction.
// Input is 48 kHz mono signed 16-bit PCM in the host's native byte order.
class AlsaPlayback {
public:
    enum class Mode { blocking, nonblocking };
    explicit AlsaPlayback(const std::string& device);
    AlsaPlayback(const std::string& device, Mode mode);
    ~AlsaPlayback();
    AlsaPlayback(const AlsaPlayback&) = delete;
    AlsaPlayback& operator=(const AlsaPlayback&) = delete;

    void write(std::span<const std::int16_t> samples);
    // Drain the device and release it. Repeating a successful finish is safe.
    // ALSA failures throw std::system_error. Destruction discards pending samples.
    void finish();
    // Interruptible mode. One transfer, zero when the device cannot accept samples yet.
    [[nodiscard]] std::size_t try_write(std::span<const std::int16_t> samples);
    // Poll until all accepted samples have played. stop() may interrupt between polls.
    [[nodiscard]] bool try_finish();
    // Snapshot the PCM device clock, discard its queue, and return played 48 kHz samples.
    [[nodiscard]] std::uint64_t stop();

private:
    std::unique_ptr<detail::AlsaPcm> device_;
    std::uint64_t submitted_ = 0;
    std::uint64_t played_before_prepare_ = 0;
    std::uint64_t stopped_at_ = 0;
    bool finishing_ = false;
    std::uint64_t played();
};

}  // namespace meili::transport
