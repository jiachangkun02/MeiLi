#include "media/video_codec.hpp"

#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vpx_encoder.h>

#include <algorithm>
#include <limits>
#include <utility>

namespace media {
namespace {

constexpr std::size_t max_packet_bytes = 2 * 1024 * 1024;

struct CodecContext {
    vpx_codec_ctx_t native{};
    ~CodecContext() { reset(); }
    void reset() {
        if (native.iface) vpx_codec_destroy(&native);
        native = {};
    }
};

Error codec_error(ErrorCode code, const char* operation, vpx_codec_err_t rc) {
    return {code, std::string(operation) + ": " + vpx_codec_err_to_string(rc)};
}

bool supported_geometry(unsigned width, unsigned height) {
    return width > 0 && height > 0 && !(width % 2) && !(height % 2) &&
           width <= max_i420_width && height <= max_i420_height;
}

void copy_rows(std::uint8_t* dst, size_t dst_stride, const std::uint8_t* src,
               size_t src_stride, unsigned width, unsigned height) {
    for (unsigned y = 0; y < height; ++y)
        std::copy_n(src + y * src_stride, width, dst + y * dst_stride);
}

} // namespace

struct Vp8Encoder::Impl {
    CodecContext codec;
    std::unique_ptr<vpx_image_t, decltype(&vpx_img_free)> image{nullptr, vpx_img_free};
    vpx_codec_pts_t tick = 0;

    Status configure(unsigned width, unsigned height) {
        vpx_codec_enc_cfg_t cfg{};
        auto rc = vpx_codec_enc_config_default(vpx_codec_vp8_cx(), &cfg, 0);
        if (rc != VPX_CODEC_OK) return codec_error(ErrorCode::processor_failed, "VP8 defaults", rc);
        cfg.g_w = width;
        cfg.g_h = height;
        cfg.g_threads = 1;
        cfg.g_timebase = {1, 30};
        cfg.g_lag_in_frames = 0;
        cfg.rc_dropframe_thresh = 0;
        cfg.rc_resize_allowed = 0;
        cfg.rc_target_bitrate = std::clamp(width * height / 250, 128u, 3500u);
        cfg.kf_max_dist = 120;
        image.reset(vpx_img_alloc(nullptr, VPX_IMG_FMT_I420, width, height, 16));
        if (!image) return Error{ErrorCode::capacity_exceeded, "allocating VP8 encoder image"};
        codec.reset();
        tick = 0;
        rc = vpx_codec_enc_init(&codec.native, vpx_codec_vp8_cx(), &cfg, 0);
        if (rc == VPX_CODEC_OK) rc = vpx_codec_control(&codec.native, VP8E_SET_CPUUSED, 6);
        if (rc != VPX_CODEC_OK) {
            codec.reset();
            return codec_error(ErrorCode::processor_failed, "initializing VP8 encoder", rc);
        }
        return ok();
    }
};

Vp8Encoder::Vp8Encoder() : impl_(std::make_unique<Impl>()) {}
Vp8Encoder::~Vp8Encoder() = default;

Result<Vp8Packet> Vp8Encoder::encode(const VideoFrame& frame, bool force_keyframe) {
    auto checked = validate_frame(frame);
    if (auto* err = std::get_if<Error>(&checked)) return std::move(*err);
    auto& c = *impl_;
    if (!c.codec.native.iface || !c.image || frame.width != c.image->d_w || frame.height != c.image->d_h ||
        c.tick == std::numeric_limits<vpx_codec_pts_t>::max()) {
        auto configured = c.configure(frame.width, frame.height);
        if (auto* err = std::get_if<Error>(&configured)) return std::move(*err);
    }
    for (unsigned p = 0; p < 3; ++p) {
        const unsigned shift = p != 0;
        const auto& plane = frame.planes_i420[p];
        copy_rows(c.image->planes[p], c.image->stride[p], plane.bytes.data(), plane.stride,
                  frame.width >> shift, frame.height >> shift);
    }
    const auto rc = vpx_codec_encode(&c.codec.native, c.image.get(), c.tick++, 1,
                                     force_keyframe ? VPX_EFLAG_FORCE_KF : 0, VPX_DL_REALTIME);
    if (rc != VPX_CODEC_OK) {
        c.codec.reset();
        return codec_error(ErrorCode::processor_failed, "encoding VP8 frame", rc);
    }
    vpx_codec_iter_t iter = nullptr;
    while (const auto* pkt = vpx_codec_get_cx_data(&c.codec.native, &iter)) {
        if (pkt->kind != VPX_CODEC_CX_FRAME_PKT) continue;
        const auto& f = pkt->data.frame;
        if (f.sz == 0 || f.sz > max_packet_bytes || (f.flags & VPX_FRAME_IS_INVISIBLE)) break;
        const auto* begin = static_cast<const std::uint8_t*>(f.buf);
        return Vp8Packet{frame.meta, {begin, begin + f.sz}, (f.flags & VPX_FRAME_IS_KEY) != 0};
    }
    c.codec.reset();
    return Error{ErrorCode::processor_failed, "VP8 encoder did not return one visible frame"};
}

struct Vp8Decoder::Impl {
    CodecContext codec;

    Error reject(const char* reason) {
        codec.reset();
        return {ErrorCode::invalid_frame, reason};
    }
};
Vp8Decoder::Vp8Decoder() : impl_(std::make_unique<Impl>()) {}
Vp8Decoder::~Vp8Decoder() = default;

Result<std::optional<VideoFrame>> Vp8Decoder::decode_next(std::span<const std::uint8_t> packet, FrameMeta meta) {
    auto& c = *impl_;
    if (meta.duration && meta.duration->count() <= 0)
        return Error{ErrorCode::invalid_frame, "invalid VP8 frame duration"};
    if (packet.size() > max_packet_bytes) {
        c.codec.reset();
        return Error{ErrorCode::capacity_exceeded, "VP8 access unit exceeds 2 MiB"};
    }
    if (packet.size() < 3) return c.reject("missing VP8 frame header");
    const bool show_frame = (packet[0] & 0x10) != 0;
    const bool key = !(packet[0] & 1);
    const auto header = key ? 10u : 3u;
    const unsigned partition_bytes = (packet[0] >> 5) | (unsigned(packet[1]) << 3) |
                                     (unsigned(packet[2]) << 11);
    if (packet.size() < header || partition_bytes > packet.size() - header)
        return c.reject("truncated VP8 frame");
    auto& ctx = c.codec.native;
    if (key) {
        // VP8 dimensions only change on a keyframe. Check before the native
        // decoder allocates its reference buffers, including on resize.
        vpx_codec_stream_info_t info{};
        info.sz = sizeof(info);
        auto rc = vpx_codec_peek_stream_info(vpx_codec_vp8_dx(), packet.data(), packet.size(), &info);
        if (rc != VPX_CODEC_OK || !info.is_kf) return c.reject("invalid VP8 keyframe");
        if (!supported_geometry(info.w, info.h)) {
            c.codec.reset();
            return Error{ErrorCode::unsupported_format, "VP8 geometry exceeds I420 contract"};
        }
        if (!ctx.iface) {
            vpx_codec_dec_cfg_t config{};
            config.threads = 1;
            rc = vpx_codec_dec_init(&ctx, vpx_codec_vp8_dx(), &config, 0);
            if (rc != VPX_CODEC_OK) {
                c.codec.reset();
                return codec_error(ErrorCode::processor_failed, "initializing VP8 decoder", rc);
            }
        }
    } else if (!ctx.iface) {
        return Error{ErrorCode::invalid_state, "VP8 decoder needs a keyframe"};
    }
    if (vpx_codec_decode(&ctx, packet.data(), packet.size(), nullptr, 0) != VPX_CODEC_OK)
        return c.reject("VP8 decoder rejected frame");
    vpx_codec_iter_t iter = nullptr;
    auto* image = vpx_codec_get_frame(&ctx, &iter);
    if (!show_frame && !image) return std::optional<VideoFrame>{};
    int corrupt = 0;
    if (!image || image->fmt != VPX_IMG_FMT_I420 || !supported_geometry(image->d_w, image->d_h) ||
        vpx_codec_control(&ctx, VP8D_GET_FRAME_CORRUPTED, &corrupt) != VPX_CODEC_OK || corrupt)
        return c.reject("invalid decoded VP8 image");

    VideoFrame frame;
    frame.meta = meta;
    frame.width = image->d_w;
    frame.height = image->d_h;
    for (unsigned p = 0; p < 3; ++p) {
        const unsigned shift = p != 0;
        auto& plane = frame.planes_i420[p];
        const auto cols = frame.width >> shift;
        const auto rows = frame.height >> shift;
        plane.stride = cols;
        plane.bytes.resize(static_cast<size_t>(cols) * rows);
        copy_rows(plane.bytes.data(), cols, image->planes[p], image->stride[p], cols, rows);
    }
    return std::optional<VideoFrame>{std::move(frame)};
}

Result<VideoFrame> Vp8Decoder::decode(std::span<const std::uint8_t> packet, FrameMeta meta) {
    auto result = decode_next(packet, meta);
    if (auto* error = std::get_if<Error>(&result)) return std::move(*error);
    auto& frame = std::get<std::optional<VideoFrame>>(result);
    if (!frame) return Error{ErrorCode::no_output, "VP8 reference consumed without a display frame"};
    return std::move(*frame);
}
} // namespace media
