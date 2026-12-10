#include "media/video_codec.hpp"
#include "altref_fixture.hpp"

#include <gtest/gtest.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>
#include <algorithm>
#include <cmath>

namespace {
using namespace media;

VideoFrame image(unsigned width = 48, unsigned height = 32, std::uint8_t padding = 240) {
    VideoFrame f;
    f.width = width;
    f.height = height;
    f.meta = {11, Microseconds{14000}, Microseconds{33333}, 2};
    for (size_t i = 0; i != 3; ++i) {
        unsigned cols = i ? width / 2 : width;
        unsigned rows = i ? height / 2 : height;
        auto& plane = f.planes_i420[i];
        plane.stride = cols + 8;
        plane.bytes.assign(plane.stride * rows, padding);
        for (unsigned y = 0; y < rows; ++y)
            for (unsigned x = 0; x < cols; ++x)
                plane.bytes[plane.stride * y + x] = static_cast<std::uint8_t>((i ? 70 * i : 28) + x / 3 + y / 3);
    }
    return f;
}

TEST(video_codec, padded_i420_encodes_to_a_keyframe_consumable_by_native_vpx) {
    Vp8Encoder encoder, other;
    auto input = image();
    auto result = encoder.encode(input);
    ASSERT_TRUE(std::holds_alternative<Vp8Packet>(result));
    const auto& pkt = std::get<Vp8Packet>(result);
    EXPECT_TRUE(pkt.keyframe);
    EXPECT_EQ(pkt.meta.pts, input.meta.pts);
    EXPECT_EQ(pkt.meta.duration, input.meta.duration);
    EXPECT_EQ(pkt.meta.dropped_before, 2u);
    auto different_padding = other.encode(image(48, 32, 3));
    ASSERT_TRUE(std::holds_alternative<Vp8Packet>(different_padding));
    EXPECT_EQ(pkt.bytes, std::get<Vp8Packet>(different_padding).bytes);

    vpx_codec_ctx_t native{};
    ASSERT_EQ(vpx_codec_dec_init(&native, vpx_codec_vp8_dx(), nullptr, 0), VPX_CODEC_OK);
    EXPECT_EQ(vpx_codec_decode(&native, pkt.bytes.data(), pkt.bytes.size(), nullptr, 0), VPX_CODEC_OK);
    vpx_codec_iter_t iter = nullptr;
    auto* frame = vpx_codec_get_frame(&native, &iter);
    EXPECT_NE(frame, nullptr);
    if (frame) {
        EXPECT_EQ(frame->d_w, input.width);
        EXPECT_EQ(frame->d_h, input.height);
        for (size_t p = 0; p < 3; ++p) {
            unsigned w = p ? input.width/2 : input.width;
            unsigned h = p ? input.height/2 : input.height;
            double total = 0;
            for (unsigned y = 0; y < h; ++y)
                for (unsigned x = 0; x < w; ++x)
                    total += std::abs(frame->planes[p][frame->stride[p] * y + x] -
                                      input.planes_i420[p].bytes[input.planes_i420[p].stride*y + x]);
            EXPECT_LT(total / (w*h), 4.0);
        }
    }
    EXPECT_EQ(vpx_codec_destroy(&native), VPX_CODEC_OK);
}

TEST(video_codec, ordered_delta_force_keyframe_and_resize_keep_metadata) {
    Vp8Encoder encoder;
    Vp8Decoder decoder;
    for (unsigned n = 0; n < 4; ++n) {
        auto input = image(n == 3 ? 32 : 48, 32);
        input.meta.sequence = n;
        auto result = encoder.encode(input, n == 2);
        ASSERT_TRUE(std::holds_alternative<Vp8Packet>(result));
        auto& packet = std::get<Vp8Packet>(result);
        EXPECT_EQ(packet.keyframe, n != 1);
        auto output = decoder.decode(packet.bytes, packet.meta);
        ASSERT_TRUE(std::holds_alternative<VideoFrame>(output));
        auto& f = std::get<VideoFrame>(output);
        EXPECT_EQ(f.width, input.width);
        EXPECT_EQ(f.height, input.height);
        EXPECT_EQ(f.meta.sequence, n);
        EXPECT_EQ(f.meta.pts, input.meta.pts);
        EXPECT_EQ(f.meta.duration, input.meta.duration);
        EXPECT_EQ(f.meta.dropped_before, input.meta.dropped_before);
        EXPECT_TRUE(std::holds_alternative<std::monostate>(validate_frame(f)));
        EXPECT_EQ(f.planes_i420[1].stride, input.width/2);
    }
}

TEST(video_codec, rejects_invalid_geometry_packets_and_delta_without_reference) {
    Vp8Encoder encoder;
    Vp8Decoder decoder;
    auto f = image();
    f.planes_i420[0].stride = 1;
    EXPECT_TRUE(std::holds_alternative<Error>(encoder.encode(f)));
    auto valid = std::get<Vp8Packet>(encoder.encode(image()));
    auto delta = std::get<Vp8Packet>(encoder.encode(image()));
    EXPECT_FALSE(delta.keyframe);
    EXPECT_TRUE(std::holds_alternative<Error>(decoder.decode(delta.bytes)));
    EXPECT_TRUE(std::holds_alternative<Error>(decoder.decode({})));
    EXPECT_TRUE(std::holds_alternative<Error>(decoder.decode(std::span(valid.bytes).first(8))));
    auto too_wide = valid.bytes;
    too_wide[6] = 0xff;
    too_wide[7] = 0x3f;
    auto rejected = decoder.decode(too_wide);
    ASSERT_TRUE(std::holds_alternative<Error>(rejected));
    EXPECT_EQ(std::get<Error>(rejected).code, ErrorCode::unsupported_format);
    EXPECT_TRUE(std::holds_alternative<VideoFrame>(decoder.decode(valid.bytes)));
    EXPECT_TRUE(std::holds_alternative<VideoFrame>(decoder.decode(delta.bytes)));
}

TEST(video_codec, frame_only_api_consumes_the_invisible_reference_before_next_display_frame) {
    Vp8Decoder decoder;
    ASSERT_TRUE(std::holds_alternative<VideoFrame>(decoder.decode(vp8_fixture::keyframe)));
    auto hidden = decoder.decode(vp8_fixture::alternate_reference);
    ASSERT_TRUE(std::holds_alternative<Error>(hidden));
    EXPECT_EQ(std::get<Error>(hidden).code, ErrorCode::no_output);
    EXPECT_TRUE(std::holds_alternative<VideoFrame>(decoder.decode(vp8_fixture::visible_delta)));
}

TEST(video_codec, stream_delivers_native_y_u_v_pixels_after_an_invisible_reference) {
    struct ReferenceDecoder {
        vpx_codec_ctx_t ctx{};
        ~ReferenceDecoder() { if (ctx.iface) vpx_codec_destroy(&ctx); }
    } native;
    ASSERT_EQ(vpx_codec_dec_init(&native.ctx, vpx_codec_vp8_dx(), nullptr, 0), VPX_CODEC_OK);
    const std::array<std::span<const std::uint8_t>, 3> packets{
        vp8_fixture::keyframe, vp8_fixture::alternate_reference, vp8_fixture::visible_delta};
    Vp8Decoder decoder;
    for (std::size_t i = 0; i < packets.size(); ++i) {
        SCOPED_TRACE(i);
        const auto packet = packets[i];
        ASSERT_EQ(vpx_codec_decode(&native.ctx, packet.data(), packet.size(), nullptr, 0), VPX_CODEC_OK);
        vpx_codec_iter_t iter = nullptr;
        const auto* reference = vpx_codec_get_frame(&native.ctx, &iter);
        ASSERT_EQ(reference != nullptr, i != 1);
        FrameMeta meta{};
        meta.sequence = i;
        auto result = decoder.decode_next(packet, meta);
        ASSERT_TRUE(std::holds_alternative<std::optional<VideoFrame>>(result));
        auto& displayed = std::get<std::optional<VideoFrame>>(result);
        ASSERT_EQ(displayed.has_value(), reference != nullptr);
        if (!displayed) continue;
        ASSERT_EQ(displayed->width, reference->d_w);
        ASSERT_EQ(displayed->height, reference->d_h);
        EXPECT_EQ(displayed->meta.sequence, i);
        for (std::size_t p = 0; p < displayed->planes_i420.size(); ++p) {
            SCOPED_TRACE(p);
            const auto& output = displayed->planes_i420[p];
            const auto width = reference->d_w >> (p != 0);
            const auto height = reference->d_h >> (p != 0);
            ASSERT_EQ(output.stride, width);
            ASSERT_EQ(output.bytes.size(), output.stride * height);
            for (unsigned y = 0; y < height; ++y) {
                const auto* expected = reference->planes[p] + reference->stride[p] * y;
                ASSERT_TRUE(std::equal(expected, expected + width, output.bytes.data() + y * output.stride))
                    << "mismatched decoded pixels on row " << y;
            }
        }
    }
}
} // namespace
