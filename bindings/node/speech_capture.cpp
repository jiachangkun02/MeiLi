#include "capture_control.hpp"
#include "media/frame.hpp"
#include "media/speech_framer.hpp"
#include "transport/alsa_capture.hpp"

#include <node_api.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>

namespace {

using Frame = media::SpeechFramer::Frames::value_type;
using meili::transport::AlsaCapture;
constexpr napi_type_tag capture_tag{0x0df09db8250a4e29, 0xbbeb9c0a39f91460};

void check(napi_status status) {
    if (status != napi_ok) throw status;
}

struct BadArgument { const char* message; };
struct EnvironmentClosing {};

template <auto Function>
napi_value callback(napi_env env, napi_callback_info info) noexcept {
    try {
        return Function(env, info);
    } catch (const BadArgument& e) {
        (void)napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", e.message);
    } catch (napi_status status) {
        if (status != napi_pending_exception) {
            bool pending = false;
            if (napi_is_exception_pending(env, &pending) == napi_ok && !pending)
                (void)napi_throw_error(env, "ERR_NAPI_CALL", "Node-API capture operation failed");
        }
    } catch (const std::bad_alloc&) {
        (void)napi_throw_error(env, "capacity_exceeded", "Cannot allocate speech capture storage");
    } catch (const std::exception& e) {
        (void)napi_throw_error(env, "adapter_failed", e.what());
    } catch (...) {
        (void)napi_throw_error(env, "adapter_failed", "Unexpected speech capture failure");
    }
    return nullptr;
}

struct Capture {
    explicit Capture(meili::binding::CaptureOpenOptions options) : options(std::move(options)) {}

    const meili::binding::CaptureOpenOptions options;
    napi_threadsafe_function dispatch{};
    std::thread worker;
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> outstanding{0}; // Includes frames waiting in the JS iterator.
    std::exception_ptr failure;
    std::atomic<bool> failed{false}; // Publishes failure before the terminal notification.

    // Only the JS thread accesses these fields.
    std::size_t delivered = 0;
    bool error_reported = false;
    bool finished = false;
    napi_deferred closing{};

    void publish(Frame frame) {
        // Only this producer reserves slots. JS returns one when a reader takes a frame.
        if (outstanding.load() >= options.capacity_frames)
            throw media::Error{media::ErrorCode::capacity_exceeded, "Speech capture frame queue is full"};
        auto item = std::make_unique<Frame>(std::move(frame));
        ++outstanding;
        const auto status = napi_call_threadsafe_function(dispatch, item.get(), napi_tsfn_nonblocking);
        if (status == napi_closing) throw EnvironmentClosing{};
        if (status != napi_ok)
            throw media::Error{media::ErrorCode::adapter_failed, "Cannot dispatch a speech capture frame"};
        (void)item.release();
    }

    void record() {
        if (stop.load()) return;
        AlsaCapture input(options.device, AlsaCapture::Mode::nonblocking);
        media::SpeechFramer framer;
        std::array<std::int16_t, media::max_pcm_samples> samples;
        while (!stop.load()) {
            const auto count = input.try_read(samples);
            if (count == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            auto result = framer.push(std::span(samples).first(count));
            if (auto* error = std::get_if<media::Error>(&result)) throw std::move(*error);
            for (auto& frame : std::get<media::SpeechFramer::Frames>(result)) {
                if (stop.load()) break;
                publish(std::move(frame));
            }
        }
        input.close();
    }

    void run() noexcept {
        try {
            record();
        } catch (const EnvironmentClosing&) {
            return; // napi_closing consumes the producer's TSFN acquisition.
        } catch (...) {
            failure = std::current_exception();
            failed.store(true);
        }
        // record() has released ALSA. Audio can occupy at most capacity_frames
        // entries, so a separate slot is always available for this completion.
        if (napi_call_threadsafe_function(dispatch, nullptr, napi_tsfn_nonblocking) != napi_closing)
            (void)napi_release_threadsafe_function(dispatch, napi_tsfn_release);
    }
};

struct Handle {
    std::shared_ptr<Capture> capture;
    napi_ref close_promise{};
};

void finalize_handle(napi_env env, void* pointer, void*) noexcept {
    std::unique_ptr<Handle> handle(static_cast<Handle*>(pointer));
    handle->capture->stop.store(true);
    if (handle->close_promise) (void)napi_delete_reference(env, handle->close_promise);
}

void finalize_dispatch(napi_env, void* pointer, void*) noexcept {
    std::unique_ptr<std::shared_ptr<Capture>> owner(static_cast<std::shared_ptr<Capture>*>(pointer));
    auto& state = **owner;
    // Node may tear down a worker_threads environment while ALSA is idle.
    // The nonblocking read loop observes stop even if no more callbacks can run.
    state.stop.store(true);
    if (state.worker.joinable()) state.worker.join();
}

napi_value as_error(napi_env env, media::ErrorCode code, const char* detail) {
    napi_value js_code, message, error;
    check(napi_create_string_utf8(env, media::error_code_name(code).data(), NAPI_AUTO_LENGTH, &js_code));
    check(napi_create_string_utf8(env, detail, NAPI_AUTO_LENGTH, &message));
    check(napi_create_error(env, js_code, message, &error));
    return error;
}

napi_value failure_value(napi_env env, const std::exception_ptr& failure) {
    try {
        std::rethrow_exception(failure);
    } catch (const media::Error& e) {
        return as_error(env, e.code, e.detail.c_str());
    } catch (const std::bad_alloc&) {
        return as_error(env, media::ErrorCode::capacity_exceeded, "Cannot allocate speech capture storage");
    } catch (const std::system_error& e) {
        return as_error(env, media::ErrorCode::adapter_failed, e.what());
    } catch (const std::exception& e) {
        return as_error(env, media::ErrorCode::processor_failed, e.what());
    } catch (...) {
        return as_error(env, media::ErrorCode::adapter_failed, "Unexpected speech capture failure");
    }
}

napi_value samples_value(napi_env env, const Frame& frame) {
    const auto bytes = frame.size() * sizeof(std::int16_t);
    void* data;
    napi_value buffer, view;
    check(napi_create_arraybuffer(env, bytes, &data, &buffer));
    std::memcpy(data, frame.data(), bytes);
    check(napi_create_typedarray(env, napi_int16_array, frame.size(), buffer, 0, &view));
    return view;
}

void call_js(napi_env env, napi_value callback, void* context, void* data) noexcept {
    std::unique_ptr<Frame> frame(static_cast<Frame*>(data));
    if (!env) return; // Environment teardown still drains ownership of every queued frame.
    auto& state = *static_cast<Capture*>(context);
    try {
        napi_value undefined;
        check(napi_get_undefined(env, &undefined));
        if (!frame) {
            state.finished = true;
            if (state.closing) check(napi_resolve_deferred(env, std::exchange(state.closing, nullptr), undefined));
        }
        napi_value nil;
        check(napi_get_null(env, &nil));
        napi_value args[]{nil, nil};
        if (state.failed.load() && !state.error_reported) {
            state.error_reported = true;
            args[0] = failure_value(env, state.failure);
        } else if (frame && !state.error_reported && !state.stop.load()) {
            args[1] = samples_value(env, *frame);
            ++state.delivered;
        } else {
            return;
        }
        check(napi_call_function(env, undefined, callback, 2, args, nullptr));
    } catch (napi_status status) {
        state.stop.store(true);
        if (status != napi_pending_exception)
            (void)napi_throw_error(env, "ERR_NAPI_CALL", "Cannot deliver a speech capture event");
    }
}

Handle& receiver(napi_env env, napi_value self) {
    bool matches = false;
    check(napi_check_object_type_tag(env, self, &capture_tag, &matches));
    if (!matches) throw BadArgument{"Expected a native speech capture receiver"};
    void* handle;
    check(napi_unwrap(env, self, &handle));
    return *static_cast<Handle*>(handle);
}

napi_value close(napi_env env, napi_callback_info info) {
    napi_value self, args[2];
    std::size_t count = 2;
    check(napi_get_cb_info(env, info, &count, args, &self, nullptr));
    if (count != 1) throw BadArgument{"Expected a capture close request"};
    auto& handle = receiver(env, self);
    meili::binding::parse_capture_close(env, args[0]);
    auto& state = *handle.capture;
    state.stop.store(true);
    napi_value promise;
    if (handle.close_promise) {
        check(napi_get_reference_value(env, handle.close_promise, &promise));
    } else {
        napi_deferred deferred;
        check(napi_create_promise(env, &deferred, &promise));
        check(napi_create_reference(env, promise, 1, &handle.close_promise));
        if (state.finished) {
            napi_value undefined;
            check(napi_get_undefined(env, &undefined));
            check(napi_resolve_deferred(env, deferred, undefined));
        } else {
            state.closing = deferred;
        }
    }
    return promise;
}

napi_value release_frame(napi_env env, napi_callback_info info) {
    napi_value self, unused;
    std::size_t count = 1;
    check(napi_get_cb_info(env, info, &count, &unused, &self, nullptr));
    if (count != 0) throw BadArgument{"Expected no arguments for releaseFrame"};
    auto& state = *receiver(env, self).capture;
    if (state.delivered == 0) {
        check(napi_throw_error(env, "invalid_state", "No delivered capture frame to release"));
        return nullptr;
    }
    --state.delivered;
    --state.outstanding;
    napi_value undefined;
    check(napi_get_undefined(env, &undefined));
    return undefined;
}

napi_value start(napi_env env, napi_callback_info info) {
    napi_value args[3];
    std::size_t count = 3;
    check(napi_get_cb_info(env, info, &count, args, nullptr, nullptr));
    if (count != 2) throw BadArgument{"Expected a capture open request and callback"};
    auto options = meili::binding::parse_capture_open(env, args[0]);
    napi_valuetype type;
    check(napi_typeof(env, args[1], &type));
    if (type != napi_function) throw BadArgument{"Expected a capture callback"};

    auto state = std::make_shared<Capture>(std::move(options));
    auto handle = std::make_unique<Handle>(Handle{state});
    napi_value object, name;
    check(napi_create_object(env, &object));
    check(napi_type_tag_object(env, object, &capture_tag));
    const napi_property_descriptor methods[]{
        {"close", nullptr, callback<close>, nullptr, nullptr, nullptr, napi_default_method, nullptr},
        {"releaseFrame", nullptr, callback<release_frame>, nullptr, nullptr, nullptr, napi_default_method, nullptr},
    };
    check(napi_define_properties(env, object, 2, methods));
    check(napi_wrap(env, object, handle.get(), finalize_handle, nullptr, nullptr));
    (void)handle.release();

    check(napi_create_string_utf8(env, "MeiLiSpeechCapture", NAPI_AUTO_LENGTH, &name));
    auto owner = std::make_unique<std::shared_ptr<Capture>>(state);
    check(napi_create_threadsafe_function(env, args[1], nullptr, name, state->options.capacity_frames + 1, 1,
                                          owner.get(), finalize_dispatch, state.get(), call_js, &state->dispatch));
    (void)owner.release();
    try {
        state->worker = std::thread(&Capture::run, state.get());
    } catch (...) {
        (void)napi_release_threadsafe_function(state->dispatch, napi_tsfn_abort);
        throw;
    }
    return object;
}

}  // namespace

void register_speech_capture(napi_env env, napi_value exports) {
    napi_value fn;
    check(napi_create_function(env, "startSpeechCapture", NAPI_AUTO_LENGTH, callback<start>, nullptr, &fn));
    check(napi_set_named_property(env, exports, "startSpeechCapture", fn));
}
