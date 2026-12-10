#include "media/speech_framer.hpp"

#include <node_api.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <span>
#include <variant>
#ifdef MEILI_NODE_PLAYBACK
#include "transport/alsa_playback.hpp"
#include <system_error>
#endif

#ifdef MEILI_NODE_CAPTURE
void register_speech_capture(napi_env env, napi_value exports);
#endif

namespace {

using Frames = media::SpeechFramer::Frames;
constexpr napi_type_tag framer_tag{0x38f91bd006fb4f67, 0x9cedeb6a0572b199};

void check(napi_status status) {
    if (status != napi_ok) throw status;
}

struct ArgumentError { const char* message; };
struct RateError {};

// Each exported C callback goes through this boundary. A pending JS exception
// belongs to the caller and must survive the return to Node.
template <auto Function, typename Arg>
napi_value callback(napi_env env, Arg arg) noexcept {
    try {
        return Function(env, arg);
    } catch (const ArgumentError& error) {
        (void)napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", error.message);
    } catch (const RateError&) {
        (void)napi_throw_range_error(env, "ERR_OUT_OF_RANGE", "Expected an integer sample rate from 8000 to 192000 Hz");
    } catch (napi_status status) {
        bool pending = false;
        if (status != napi_pending_exception &&
            napi_is_exception_pending(env, &pending) == napi_ok && !pending) {
            (void)napi_throw_error(env, "ERR_NAPI_CALL", "Node-API operation failed");
        }
    } catch (const std::bad_alloc&) {
        (void)napi_throw_error(env, "capacity_exceeded", "Cannot allocate speech frame storage");
#ifdef MEILI_NODE_PLAYBACK
    } catch (const std::system_error& error) {
        (void)napi_throw_error(env, "adapter_failed", error.what());
#endif
    } catch (const std::exception& error) {
        (void)napi_throw_error(env, "processor_failed", error.what());
    } catch (...) {
        (void)napi_throw_error(env, "processor_failed", "Unexpected native speech framer failure");
    }
    return nullptr;
}

struct Arguments {
    napi_value self{};
    napi_value values[2]{};
    explicit Arguments(napi_env env, napi_callback_info info, std::size_t expected) {
        std::size_t count = 2;
        check(napi_get_cb_info(env, info, &count, values, &self, nullptr));
        if (count != expected) throw ArgumentError{"Unexpected number of framer arguments"};
    }
};

void finalize(napi_env, void* pointer, void*) noexcept {
    delete static_cast<media::SpeechFramer*>(pointer);
}

std::uint32_t sample_rate(napi_env env, napi_value value) {
    napi_valuetype type;
    check(napi_typeof(env, value, &type));
    if (type != napi_number) throw ArgumentError{"Expected a numeric sample rate"};
    double hz;
    check(napi_get_value_double(env, value, &hz));
    if (!(hz >= 8000 && hz <= 192000) || std::trunc(hz) != hz) throw RateError{};
    return static_cast<std::uint32_t>(hz);
}

enum class FramerMode { capture, playback, realtime_input };

template <FramerMode Mode>
napi_value construct(napi_env env, napi_callback_info info) {
    napi_value target;
    check(napi_get_new_target(env, info, &target));
    if (!target) throw ArgumentError{"Construct the framer with new"};
    Arguments args(env, info, Mode == FramerMode::playback ? 1 : 0);
    std::unique_ptr<media::SpeechFramer> framer;
    if constexpr (Mode == FramerMode::playback) {
        auto hz = sample_rate(env, args.values[0]);
        // Direct initialization preserves copy elision for this nonmovable stream.
        framer.reset(new media::SpeechFramer(media::SpeechFramer::for_playback(hz)));
    } else if constexpr (Mode == FramerMode::realtime_input) {
        framer.reset(new media::SpeechFramer(media::SpeechFramer::for_realtime_input()));
    } else {
        framer = std::make_unique<media::SpeechFramer>();
    }
    check(napi_type_tag_object(env, args.self, &framer_tag));
    check(napi_wrap(env, args.self, framer.get(), finalize, nullptr, nullptr));
    (void)framer.release();  // Ownership transfers only after napi_wrap succeeds.
    return args.self;
}

media::SpeechFramer& receiver(napi_env env, napi_value self) {
    bool matches;
    check(napi_check_object_type_tag(env, self, &framer_tag, &matches));
    if (!matches) throw ArgumentError{"Expected a native framer receiver"};
    void* pointer;
    check(napi_unwrap(env, self, &pointer));
    return *static_cast<media::SpeechFramer*>(pointer);
}

std::span<const std::int16_t> samples(napi_env env, napi_value value) {
    bool is_typed;
    check(napi_is_typedarray(env, value, &is_typed));
    if (!is_typed) throw ArgumentError{"Expected an Int16Array"};
    napi_typedarray_type type;
    std::size_t length;
    void* data;
    napi_value backing;
    check(napi_get_typedarray_info(env, value, &type, &length, &data, &backing, nullptr));
    if (type != napi_int16_array) throw ArgumentError{"Expected an Int16Array"};
    bool is_arraybuffer;
    check(napi_is_arraybuffer(env, backing, &is_arraybuffer));
    if (!is_arraybuffer) throw ArgumentError{"Shared input buffers are unsupported"};
    bool detached;
    check(napi_is_detached_arraybuffer(env, backing, &detached));
    if (detached) throw ArgumentError{"The input buffer has been detached"};
    // Node returns the view's starting address, already including its byte offset.
    return {static_cast<const std::int16_t*>(data), length};
}

napi_value to_js(napi_env env, const media::Result<Frames>& result) {
    if (const auto* error = std::get_if<media::Error>(&result)) {
        check(napi_throw_error(env, media::error_code_name(error->code).data(), error->detail.c_str()));
        return nullptr;
    }
    const auto& frames = std::get<Frames>(result);
    napi_value list;
    check(napi_create_array_with_length(env, frames.size(), &list));
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& frame = frames[i];
        const auto bytes = frame.size() * sizeof(std::int16_t);
        void* data;
        napi_value buffer;
        check(napi_create_arraybuffer(env, bytes, &data, &buffer));
        if (bytes) std::memcpy(data, frame.data(), bytes);
        napi_value view;
        check(napi_create_typedarray(env, napi_int16_array, frame.size(), buffer, 0, &view));
        check(napi_set_element(env, list, static_cast<std::uint32_t>(i), view));
    }
    return list;
}

napi_value push(napi_env env, napi_callback_info info) {
    Arguments args(env, info, 1);
    auto& framer = receiver(env, args.self);
    return to_js(env, framer.push(samples(env, args.values[0])));
}

napi_value flush(napi_env env, napi_callback_info info) {
    Arguments args(env, info, 0);
    return to_js(env, receiver(env, args.self).flush());
}

#ifdef MEILI_NODE_PLAYBACK
using AlsaOutput = meili::transport::AlsaPlayback;
constexpr napi_type_tag playback_tag{0x6f3a913e9bb10523, 0xadd62a51983b427c};

napi_value open_playback(napi_env env, napi_callback_info info) {
    Arguments args(env, info, 1);
    napi_value target;
    check(napi_get_new_target(env, info, &target));
    if (!target) throw ArgumentError{"Construct the ALSA playback device with new"};
    std::size_t length;
    check(napi_get_value_string_utf8(env, args.values[0], nullptr, 0, &length));
    std::string name(length + 1, '\0');
    check(napi_get_value_string_utf8(env, args.values[0], name.data(), name.size(), &length));
    name.resize(length);
    auto device = std::make_unique<AlsaOutput>(name, AlsaOutput::Mode::nonblocking);
    check(napi_type_tag_object(env, args.self, &playback_tag));
    check(napi_wrap(env, args.self, device.get(), [](napi_env, void* p, void*) {
        delete static_cast<AlsaOutput*>(p);
    }, nullptr, nullptr));
    (void)device.release();
    return args.self;
}

AlsaOutput& playback_receiver(napi_env env, napi_value self) {
    bool matches;
    check(napi_check_object_type_tag(env, self, &playback_tag, &matches));
    if (!matches) throw ArgumentError{"Expected an ALSA playback receiver"};
    void* raw;
    check(napi_unwrap(env, self, &raw));
    return *static_cast<AlsaOutput*>(raw);
}

napi_value write_playback(napi_env env, napi_callback_info info) {
    Arguments args(env, info, 1);
    const auto count = playback_receiver(env, args.self).try_write(samples(env, args.values[0]));
    napi_value value;
    check(napi_create_double(env, static_cast<double>(count), &value));
    return value;
}
napi_value finish_playback(napi_env env, napi_callback_info info) {
    Arguments args(env, info, 0);
    napi_value value;
    check(napi_get_boolean(env, playback_receiver(env, args.self).try_finish(), &value));
    return value;
}
napi_value stop_playback(napi_env env, napi_callback_info info) {
    Arguments args(env, info, 0);
    napi_value value;
    check(napi_create_double(env, static_cast<double>(playback_receiver(env, args.self).stop()), &value));
    return value;
}
#endif

napi_value initialize(napi_env env, napi_value exports) {
    const napi_property_descriptor methods[]{
        {"push", nullptr, callback<push>, nullptr, nullptr, nullptr, napi_default_method, nullptr},
        {"flush", nullptr, callback<flush>, nullptr, nullptr, nullptr, napi_default_method, nullptr},
    };
    const auto define_framer = [&](const char* name, napi_callback constructor) {
        napi_value ctor;
        check(napi_define_class(env, name, NAPI_AUTO_LENGTH, constructor, nullptr, 2, methods, &ctor));
        check(napi_set_named_property(env, exports, name, ctor));
    };
    define_framer("SpeechFramer", callback<construct<FramerMode::capture>>);
    define_framer("PlaybackFramer", callback<construct<FramerMode::playback>>);
    define_framer("RealtimeInputFramer", callback<construct<FramerMode::realtime_input>>);
#ifdef MEILI_NODE_PLAYBACK
    const napi_property_descriptor playback_methods[]{
        {"tryWrite", nullptr, callback<write_playback>, nullptr, nullptr, nullptr, napi_default_method, nullptr},
        {"tryFinish", nullptr, callback<finish_playback>, nullptr, nullptr, nullptr, napi_default_method, nullptr},
        {"stop", nullptr, callback<stop_playback>, nullptr, nullptr, nullptr, napi_default_method, nullptr},
    };
    napi_value device;
    check(napi_define_class(env, "AlsaReplyPlayback", NAPI_AUTO_LENGTH, callback<open_playback>,
                            nullptr, 3, playback_methods, &device));
    check(napi_set_named_property(env, exports, "AlsaReplyPlayback", device));
#endif
#ifdef MEILI_NODE_CAPTURE
    register_speech_capture(env, exports);
#endif
    return exports;
}

}  // namespace

NAPI_MODULE_INIT() {
    return callback<initialize>(env, exports);
}
