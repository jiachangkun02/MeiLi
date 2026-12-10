# L3 语音输入与播放成帧

每个 `media::SpeechFramer` 处理一路单声道 S16 PCM，通过现有的 `AudioResampler` 连续重采样，按 20 ms 交付拥有样本的整帧。创建实例时选定方向和采样率，并由调用方串行驱动。开启 `MEILI_ENABLE_RESAMPLER=ON` 后链接 `meili_speech_framer`。[C++ 接口](../include/media/speech_framer.hpp) · [重采样规格](SPEC-audio-resampler.md)

| 创建方式 | 输入 | 输出 |
|---|---|---|
| `media::SpeechFramer framer;` | 48 kHz 采集音频。每次最多 960 个样本 | 16 kHz，整帧 320 个样本 |
| `auto framer = media::SpeechFramer::for_realtime_input();` | L4 的 16 kHz 输入。每次最多一秒音频 | 24 kHz 单声道 PCM16，整帧 480 个样本，结束时保留真实短尾 |
| `auto framer = media::SpeechFramer::for_playback(input_rate_hz);` | 合成器提供的 8000–192000 Hz 整数采样率。每次最多一秒音频，即 `input_rate_hz` 个样本 | 48 kHz，整帧 960 个样本。48 kHz 输入逐样本保真。可将输出交给 L2 播放端 |

播放构造校验输入采样率，超出闭区间时抛出 `std::invalid_argument`。底层转换器创建失败会抛出异常。一个实例仅处理一种输入采样率。

| 调用 | 成功交付 | 错误与重试 |
|---|---|---|
| `push(std::span<const std::int16_t>)` | 借用输入至调用返回，交付零或多帧。空输入返回空列表 | 活动流遇到超长输入返回 `capacity_exceeded`，本次消费零样本，可分块重试。结束或处理失败后调用返回 `invalid_state` |
| `flush()` | 结束输入，交付滤波器积存的整帧和最后一个非空短帧。短帧保留实际样本数。重复排空返回空列表 | 处理失败返回原始错误，输出分配失败返回 `processor_failed`。流发生处理故障后须重新构造 |

两种操作都返回 `Result<SpeechFramer::Frames>`。调用方累计每个输出帧的实际样本数，用相应的输出时钟计算下一帧的起始位置。重采样滤波器可以延迟输出，应消费每次 `push` 和最终 `flush` 的结果。中断合成时可直接销毁实例并丢弃待播尾部。

## 本地验收

构建 `speech_framer_tests`，运行 `ctest --test-dir build -R '^SpeechFramer\.' --output-on-failure --no-tests=error`。

- 将同一段 48,369 样本的扫频信号按 1–960 样本的不规则块投递，返回后覆盖采集缓冲区。输入中途必须交付整帧；所有输出与直接连续重采样的参考序列逐样本相等，共 50 个整帧和 123 样本短尾。
- 在两个半帧之间提交超限和空输入，再提交余下的样本，结果和一次提交 960 个样本一致。空流、极短流和重复结束均验证输出样本数与状态错误。

- 播放方向将不规则分块的 48 kHz 样本送过公开接口，覆盖跨帧边界的满幅值和返回后覆写输入。检查两个 960 样本整帧与 13 样本短尾逐样本保真。
- 在 8000、22050、24000、192000 Hz 下先提交超限输入，再转入一秒有效输入与非整帧尾部。按源与目标时钟核对整帧长度、总采样数和 400 Hz 音调的幅值与相位，另检查构造参数上下界。

Node 绑定的 `createRealtimeInputFramer(addonPath)` 接收任意长度的 16 kHz 样本块，内部按一秒切块。调用方应读完每次 `push()` 返回的迭代器，再修改输入或调用 `push()`、`flush()`。启用 Node 绑定后运行 `ctest -R '^speech_node_binding$'`；用例在原生 24 kHz 输出上验证 440 Hz 信号的相位、电平、帧长、短尾和重复排空。[实时输入测试](../../../bindings/node/tests/realtime_audio.test.ts)

分块拼接与重复排空的断言借鉴 LiveKit Agents 的 PCM 测试。VideoSDK 的 RTC 依赖 vsaiortc 验证重采样预热后才输出以及音频样本时钟。终结后的拒写、输入限额与 123 样本尾帧是本项目的契约。[LiveKit 分块与排空](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_audio_byte_stream.py#L13-L43) · [vsaiortc 预热与音频时钟](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_opus.py#L31-L48) · [GoogleTest 用例](../tests/speech_framer/speech_framer_test.cpp)
