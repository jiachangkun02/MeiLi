# L3 Media Engine

本层维护 C++20 的帧、媒体缓冲、处理节点与进程内媒体会话。公共头文件在 `include/media/`，入口示例是[本地音视频闭环](examples/local_loopback.cpp)。

- 改动帧、时间戳和端口结果时，先读[媒体契约](spec/SPEC-media-contract.md)。帧跨线程移动；异步交接借用内存前先复制。
- 修改错误分类、结果传播或会话诊断时按根目录指南执行，里面列有十个错误码、EOF 和暂时无输出的区别，以及可编译的传播示例。[L3 媒体错误处理](../../AGENTS.md#l3-媒体错误处理) · [原生核心日志](../../AGENTS.md#原生核心日志) · [错误与结果契约](spec/SPEC-media-contract.md#错误与结果)
- 改动背压、淘汰或队列统计时，先读[有界缓冲](spec/SPEC-media-buffer.md)。每路一个业务读者，Rigtorp 队列的生产与消费角色在缓冲锁下移交。核对顺序、缺口、容量和终止唤醒。
- 改动线程、节点串行处理或收尾时，先读[媒体会话](spec/SPEC-media-session.md)。在途调用结束后才发布最终报告，将回调、阻塞调用与回收放在锁外。
- 修改进程内送帧与读回时，先读[本地端口](spec/SPEC-local-ports.md)。设备采集与播放归 L2，应用可用媒体端口装配已有处理链。

从项目根目录完成测试构建后运行 `ctest --test-dir build/layers/l3-media-engine --output-on-failure --no-tests=error`。运行 `./build/local_loopback` 可逐样本、逐帧验证 PCM 与 I420 的处理结果。

## 重采样与编解码

| 模块 | 规格与公开接口 |
|---|---|
| 单声道 S16 流式重采样 | [重采样规格](spec/SPEC-audio-resampler.md) · [AudioResampler](include/media/audio_resampler.hpp) |
| ASR 输入的 48→16 kHz、Realtime 输入的 16→24 kHz 成帧，以及 TTS 输出的 8–192→48 kHz 播放成帧 | [语音成帧规格](spec/SPEC-speech-framer.md) · [SpeechFramer](include/media/speech_framer.hpp) |
| Opus 与 PCMU | [音频编解码规格](spec/SPEC-audio-codec.md) · [音频接口](include/media/audio_codec.hpp) |
| VP8 与 I420 | [视频编解码规格](spec/SPEC-video-codec.md) · [视频接口](include/media/video_codec.hpp) |

按需启用 `MEILI_ENABLE_RESAMPLER`、`MEILI_ENABLE_AUDIO_CODEC`、`MEILI_ENABLE_VIDEO_CODEC`。运行聚合目标 `l3_tests` 可构建该配置的本层测试。开启对应的 L2 后端时，另用 [跨层测试](tests/transport_integration/transport_test.cpp) 验证真实连接、解码结果和时钟。为音视频引入新格式时，应同时检查现有帧上限、平面 stride 和处理缓冲所有权。
