#include "capture_control.hpp"

#include "capture_control.pb.h"

#include <cstddef>

namespace meili::binding {
namespace {

using control::v1::CaptureRequest;
constexpr std::size_t max_request_bytes = 4096;
constexpr std::uint32_t max_capacity_frames = 1024;

void check(napi_status status) {
    if (status != napi_ok) throw status;
}

[[noreturn]] void invalid(napi_env env, const char* message) {
    check(napi_throw_type_error(env, "invalid_config", message));
    throw napi_pending_exception;
}

CaptureRequest parse_request(napi_env env, napi_value value) {
    bool typed;
    check(napi_is_typedarray(env, value, &typed));
    if (!typed) invalid(env, "Expected a Uint8Array containing a capture request");
    napi_typedarray_type type;
    std::size_t length;
    void* data;
    napi_value backing;
    check(napi_get_typedarray_info(env, value, &type, &length, &data, &backing, nullptr));
    if (type != napi_uint8_array) invalid(env, "Expected a Uint8Array containing a capture request");
    bool unshared;
    check(napi_is_arraybuffer(env, backing, &unshared));
    if (!unshared) invalid(env, "Capture requests require an unshared ArrayBuffer");
    bool detached;
    check(napi_is_detached_arraybuffer(env, backing, &detached));
    if (detached) invalid(env, "The capture request buffer has been detached");
    if (length == 0 || length > max_request_bytes) invalid(env, "Expected 1 to 4096 capture request bytes");

    CaptureRequest request;
    // Node-API adjusts data to the start of the view, including its byte offset.
    if (!request.ParseFromArray(data, static_cast<int>(length))) invalid(env, "Malformed capture request protobuf");
    return request;
}

}  // namespace

CaptureOpenOptions parse_capture_open(napi_env env, napi_value value) {
    const auto request = parse_request(env, value);
    if (request.operation_case() != CaptureRequest::kOpen) invalid(env, "Expected an open capture request");
    const auto& open = request.open();
    if (open.device().empty() || open.device().find('\0') != std::string::npos)
        invalid(env, "Capture device must be nonempty and cannot contain a NUL byte");
    if (open.capacity_frames() == 0 || open.capacity_frames() > max_capacity_frames)
        invalid(env, "Expected capture capacity between 1 and 1024 frames");
    return {open.device(), open.capacity_frames()};
}

void parse_capture_close(napi_env env, napi_value value) {
    if (parse_request(env, value).operation_case() != CaptureRequest::kClose)
        invalid(env, "Expected a close capture request");
}

}  // namespace meili::binding
