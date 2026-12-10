#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace meili::transport {
namespace detail { class AlsaPcm; }

// Blocking Linux capture. Serialize all calls, including close and destruction.
class AlsaCapture {
public:
    explicit AlsaCapture(const std::string& device);
    ~AlsaCapture();
    AlsaCapture(const AlsaCapture&) = delete;
    AlsaCapture& operator=(const AlsaCapture&) = delete;

    // Read one transfer of native-endian signed 16-bit, 48 kHz mono samples.
    // Only the returned prefix is filled. An empty span on an open device returns zero.
    [[nodiscard]] std::size_t read(std::span<std::int16_t> destination);
    // Release unread input. Device failures are rethrown on subsequent calls.
    void close();

private:
    std::unique_ptr<detail::AlsaPcm> device_;
};

}  // namespace meili::transport
