#pragma once

#include <node_api.h>

#include <cstdint>
#include <string>

namespace meili::binding {

struct CaptureOpenOptions {
    std::string device;
    std::uint32_t capacity_frames;
};

[[nodiscard]] CaptureOpenOptions parse_capture_open(napi_env env, napi_value value);
void parse_capture_close(napi_env env, napi_value value);

}  // namespace meili::binding
