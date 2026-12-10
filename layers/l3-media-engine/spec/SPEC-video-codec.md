# L3 VP8 视频编解码

`media::Vp8Encoder` 接收 [I420 VideoFrame](SPEC-media-contract.md)，`media::Vp8Decoder` 接收完整的 VP8 压缩帧。每条视频流各自持有编解码器并按帧序串行调用。开启 `MEILI_ENABLE_VIDEO_CODEC=ON`，安装 libvpx 开发包并链接 `meili_video_codec`。[公共接口](../include/media/video_codec.hpp)

| 操作 | 调用方可观察的结果 |
|---|---|
| `encode(frame, force_keyframe)` | 接纳宽高为正偶数、最大 1280×720 的 I420。按各平面的 stride 读取可见像素。成功返回一帧自有字节、关键帧标记和输入元数据。 |
| 下一帧改变分辨率或要求关键帧 | 编码器在尺寸变化后以关键帧开始新的预测序列。也可传入 `force_keyframe=true` 在当前分辨率产生关键帧。 |
| `decode_next(packet, meta)` | 流以关键帧开始。每次消费一个完整编码帧。可见帧返回拥有三个独立平面的 I420，步长等于各平面可见宽度，元数据来自该帧。不可见参考帧更新预测状态，成功返回空的 `std::optional`。继续提交下一帧即可。 |
| `decode(packet, meta)` | 兼容需要 `Result<VideoFrame>` 的调用方。可见帧直接返回 I420。不可见参考帧已消费，`ErrorCode::no_output` 表示此次没有显示图像，调用方应保留解码器并推进到下一帧。 |
| 数据有误或超过限额 | 对空帧、截短的帧头和失去参考帧的预测帧返回错误。一帧上限 2 MiB。码流错误导致预测状态重置后，可从下一个有效关键帧恢复。 |

编码使用 libvpx 实时模式、单线程和零前瞻。应用负责播放时钟和一帧对应的时间戳。在 WebRTC 连接上，大帧需要调用方按 VP8 RTP 载荷格式分片，再在接收端重组为完整帧交给解码器。

## 本地验收

`video_codec.*` 将带行填充的 I420 编码后交给原生 libvpx 解码，逐平面检查像素误差。两份可见像素相同、填充字节不同的输入必须产生相同码流。另验证预测帧、请求关键帧、分辨率切换、元数据保留和错误后恢复。尺寸和时间戳的断言参考 VideoSDK 依赖 vsaiortc 的 `test_encoder` 与 `roundtrip_video`。LiveKit 的 `test_get_plane_returns_each_i422_plane` 用三种不同字节验证 Y/U/V 顺序，本层把这一检查用于 I420 解码。[本层 GoogleTest](../tests/video_codec/video_codec_test.cpp) · [vsaiortc 分辨率切换](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_vpx.py#L172-L186) · [vsaiortc 视频往返断言](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/codecs.py#L159-L193) · [LiveKit 平面顺序](https://github.com/livekit/python-sdks/blob/d30589b6d95bc2af91819953c0ff5d2e63f92d41/tests/rtc/test_video_frame.py#L60-L65)

不可见参考帧由本项目的独立码流验证。测试使用 libvpx 双遍编码得到的 80×48 彩色视频，按顺序送入关键帧、不可见参考帧和依赖它的可见预测帧。对同一码流分别运行原生解码器和 MeiLi，在每个可见帧逐行核对 Y、U、V 全部像素，另核对两个公开入口消费不可见帧后的返回值和后续输出。[固定测试码流](../tests/video_codec/altref_fixture.hpp)

与 `MEILI_ENABLE_WEBRTC=ON` 一起构建时，`transport_media.small_vp8_keyframe_crosses_srtp_and_preserves_luma_pattern` 将可装入一个 RTP 包的 VP8 图像经回环 SRTP 发给另一个端点，从实收数据解码，检查明暗分区以及 U、V 两个色度平面的像素值。[跨层 GoogleTest](../tests/transport_integration/transport_test.cpp)
