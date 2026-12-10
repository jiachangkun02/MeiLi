#include "media/port.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>
#include <type_traits>

using namespace media;

#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << " failed: " #expr "\n"; return EXIT_FAILURE; } } while (false)

static_assert(std::is_nothrow_move_constructible_v<AudioFrame> && !std::is_copy_constructible_v<AudioFrame>);
static_assert(std::is_nothrow_move_constructible_v<VideoFrame> && !std::is_copy_constructible_v<VideoFrame>);

bool success(const Status& result) { return std::holds_alternative<std::monostate>(result); }
bool is_error(const Status& result, ErrorCode code) {
    auto e = std::get_if<Error>(&result);
    return e && e->code == code;
}

VideoFrame picture() {
    VideoFrame frame;
    frame.width = 640;
    frame.height = 360;
    for (std::size_t p = 0; p < 3; ++p) {
        auto& plane = frame.planes_i420[p];
        plane.stride = p == 0 ? 672 : 336;
        plane.bytes.resize(plane.stride * (p == 0 ? 360 : 180));
    }
    return frame;
}

int main() {
    AudioFrame audio;
    CHECK(is_error(validate_frame(audio), ErrorCode::invalid_frame));
    audio.samples.resize(961);
    CHECK(is_error(validate_frame(audio), ErrorCode::unsupported_format));
    for (auto size : {1, 959, 960}) {
        audio.samples.resize(size);
        CHECK(success(validate_frame(audio)));
    }
    audio.sample_rate_hz = 44100;
    CHECK(is_error(validate_frame(audio), ErrorCode::unsupported_format));
    audio.sample_rate_hz = 48000;
    audio.channels = 2;
    CHECK(is_error(validate_frame(audio), ErrorCode::unsupported_format));
    audio.channels = 1;
    audio.meta.duration = Microseconds(0);
    CHECK(is_error(validate_frame(audio), ErrorCode::invalid_frame));
    audio.meta.duration = Microseconds(20000);
    CHECK(success(validate_frame(audio)));
    CHECK(payload_bytes(audio) == audio.samples.capacity() * sizeof(std::int16_t));

    auto frame = picture();
    CHECK(success(validate_frame(frame)));
    CHECK(payload_bytes(frame) == frame.planes_i420[0].bytes.capacity() +
          frame.planes_i420[1].bytes.capacity() + frame.planes_i420[2].bytes.capacity());
    frame.width = 641;
    CHECK(is_error(validate_frame(frame), ErrorCode::invalid_frame));
    frame.width = 640;
    frame.planes_i420[0].stride = 639;
    CHECK(is_error(validate_frame(frame), ErrorCode::invalid_frame));
    frame.planes_i420[0].stride = std::numeric_limits<std::size_t>::max();
    CHECK(is_error(validate_frame(frame), ErrorCode::invalid_frame));
    frame = picture();
    frame.planes_i420[1].bytes.pop_back();
    CHECK(is_error(validate_frame(frame), ErrorCode::invalid_frame));
    frame = picture();
    frame.planes_i420[0].bytes.reserve(1382401);
    CHECK(is_error(validate_frame(frame), ErrorCode::unsupported_format));
    frame = picture();
    frame.width = 1920;
    CHECK(is_error(validate_frame(frame), ErrorCode::unsupported_format));
    for (int rate : {50, 30}) {
        auto end = Microseconds::zero();
        for (int i = 0; i < rate; ++i) {
            auto begin = Microseconds(i * 1000000 / rate);
            CHECK(begin == end);
            end = Microseconds((i + 1) * 1000000 / rate);
            FrameMeta meta{static_cast<std::uint64_t>(i), begin, end - begin, 0};
            if (rate == 50) {
                audio.meta = meta;
                CHECK(success(validate_frame(audio)));
            } else {
                frame.width = 640;
                frame.meta = meta;
                CHECK(success(validate_frame(frame)));
            }
        }
        CHECK(end == Microseconds(1000000));
    }
    auto payload = audio.samples.data();
    AudioFrame moved = std::move(audio);
    CHECK(moved.samples.data() == payload);
    return EXIT_SUCCESS;
}
