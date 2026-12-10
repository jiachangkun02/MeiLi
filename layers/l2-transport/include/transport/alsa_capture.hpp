#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace meili::transport {
namespace detail { class AlsaPcm; }

// Linux capture. Serialize all calls, including close and destruction.
class AlsaCapture {
public:
    enum class Mode { blocking, nonblocking };

    explicit AlsaCapture(const std::string& device);
    AlsaCapture(const std::string& device, Mode mode);
    ~AlsaCapture();
    AlsaCapture(const AlsaCapture&) = delete;
    AlsaCapture& operator=(const AlsaCapture&) = delete;

    // In blocking mode, read native-endian signed 16-bit, 48 kHz mono samples.
    // Only the returned prefix is filled. An empty span on an open device returns zero.
    [[nodiscard]] std::size_t read(std::span<std::int16_t> destination);
    // In nonblocking mode, attempt one transfer. Returns zero when interrupted
    // or no samples are ready. Only the returned prefix is filled.
    [[nodiscard]] std::size_t try_read(std::span<std::int16_t> destination);
    // Release unread input. Device failures are rethrown on subsequent calls.
    void close();

private:
    std::size_t read_transfer(std::span<std::int16_t> destination, Mode mode);
    std::unique_ptr<detail::AlsaPcm> device_;
};

}  // namespace meili::transport
