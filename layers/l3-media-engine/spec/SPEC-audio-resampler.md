# L3 流式 PCM 重采样

`media::AudioResampler(input_hz, output_hz)` 通过 libsoxr 转换单声道、有符号 16 位 PCM。输入和输出采样率分别支持 8,000–192,000 Hz（含边界）。应用可在设备或模型边界转换到 48 kHz，再分成符合现有 `AudioFrame` 合同的帧。接口不为原始 PCM 合成 PTS，调用方按实际输出的累计采样数换算时间。

| 调用 | 可观察行为 |
|---|---|
| 构造 | 不合法的采样率抛出 `std::invalid_argument`，创建原生转换器失败抛出异常。 |
| `push(samples)` | 同一实例按顺序接收 S16 块，返回拥有存储的输出样本。空输入返回空块。最多接纳一秒输入，超限返回 `capacity_exceeded`，调用方可分块重试。 |
| `flush()` | 通知输入结束并排空滤波器。重复排空返回空块，结束后再送样本返回 `invalid_state`。 |

滤波器保留跨块状态，单次调用可能产生零个输出样本。必须合并所有 push 和最后一次 flush 的结果。使用 libsoxr 的 16 位中等质量滤波，禁用抖动。应用串行驱动每个实例。构建选项为 `MEILI_ENABLE_RESAMPLER=ON`，链接目标为 `meili_resampler`。

`resampler.*` 用例以 127 样本的不规则边界将 44.1 kHz 转为 8 kHz，检查整段与分块输出的一致性以及一秒持续时间。48→16 kHz 用例检查保留 1 kHz 信号并衰减 12 kHz 带外信号，短尾用例覆盖 8→48 kHz 和重复排空。分块、排空和采样率组合参考 LiveKit 的重采样测试；音频时钟与单声道负载参考 VideoSDK 的 RTC 依赖测试。[LiveKit 重采样用例](https://github.com/livekit/python-sdks/blob/d30589b6d95bc2af91819953c0ff5d2e63f92d41/tests/rtc/test_resampler.py) · [vsaiortc 音频测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_g711.py#L97-L165)

实时交付采用 LiveKit `test_audio_resampler` 的分块输入及尾部排空方式，并参考 vsaiortc `test_encoder_mono_8khz` 对预热和后续输出时钟的断言。本地跨层用例先建 WebRTC 连接，然后逐块输入 16 kHz 音频。在一秒输入的中点，接收端必须已经从网络解出 500 Hz 语音。结束时再排空并核对共 50 个 20 ms 帧和 48,000 个样本，此中点条件是 MeiLi 的回归断言。[LiveKit 分块与排空](https://github.com/livekit/python-sdks/blob/d30589b6d95bc2af91819953c0ff5d2e63f92d41/tests/rtc/test_resampler.py#L38-L50) · [vsaiortc 预热与时钟](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_opus.py#L31-L47) · [本地跨层测试](../tests/transport_integration/transport_test.cpp)
