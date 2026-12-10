# L3 Opus 和 G.711 μ-law 音频编解码

[公开接口](../include/media/audio_codec.hpp) 属于 `media` 命名空间，目标为 `meili_audio_codec`。Opus 复用 libopus 的语音模式及丢包补偿。G.711 μ-law 复用 librem 的编解码表。负满量程输入安全饱和，正零和负零码字都还原为 S16 的零。

## Opus

- 通过 `OpusEncoder::create(bitrate_bps)` 创建每条流独享的编码器，默认 32 kbit/s，有效配置范围 500–512000 bit/s。通过 `OpusDecoder::create()` 创建独立的解码器。调用方按流顺序串行使用实例，重新创建实例可以清除预测历史。
- `encode(frame)` 接收符合 [AudioFrame 契约](SPEC-media-contract.md) 的 48 kHz 单声道 S16。支持 2.5、5、10、20 ms，一帧分别含 120、240、480、960 个样本。更短的非标准尾块由调用方按业务决定是否合并或补齐。返回的 `OpusPacket` 拥有独立的 `payload` 并复制 `FrameMeta`，可直接用于 L2 的 Opus RTP 载荷。
- `decode(payload, meta)` 从报文取得采样数，输出 48 kHz 单声道 `AudioFrame`。每包上限为 1275 字节、20 ms。调用方从传输层提供序号和时间戳；库保留其元数据，送入有损编码器所产生的算法延迟由音频播放或同步策略处理。
- `conceal(missing_samples, meta)` 用同一解码器对一次明确的丢包执行 PLC。长度以 120 个样本为单位，最多 960 个。空数据传给 `decode` 会报告输入错误。输入格式、元数据和编解码错误均通过 `Result<T>` 交付。

## PCMU

- `encode_pcmu` 的输入为 **8 kHz 单声道 S16**；`decode_pcmu` 将 8 kHz μ-law 字节还原为同采样率单声道 S16。与 48 kHz 媒体帧对接时，应由重采样器转换采样率。
- 1 个样本对应 1 个字节；20 ms 对应 160 字节。一次接收 1–1600 个样本或字节，与 L2 PCMU RTP 端口的 200 ms 上限一致。转换逐样本处理，包括两种静音码和满量程样本。

## 验收

从工程根目录启用 `MEILI_ENABLE_AUDIO_CODEC=ON`。Linux 开发包为 `libopus-dev` 与 `librem-dev`。在当前 Linux 工具链使用 libopus 1.3.1 与 librem 0.6.0。

```sh
cmake -S . -B build-codec -DBUILD_TESTING=ON -DMEILI_ENABLE_AUDIO_CODEC=ON
cmake --build build-codec --target audio_codec_tests --parallel
ctest --test-dir build-codec -R '^audio_codec\.' --output-on-failure --no-tests=error
```

LiveKit SIP 的 `TestOpusTrackWriterSends20msFrames` 用独立解码器检查每个输出包的样本数。VideoSDK Python RTC 依赖 vsaiortc，其 `test_decoder` 检查固定静音包，`test_roundtrip_with_loss` 跳过一包并检查后续帧的格式、样本数和时间戳。[LiveKit 分包测试](https://github.com/livekit/sip/blob/75f50398d06ee4420377177c5e32a9af80b70335/pkg/sip/room_test.go#L356-L381) · [vsaiortc 丢包用例](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_opus.py#L93-L97) · [vsaiortc 往返断言](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/codecs.py#L118-L157)

MeiLi 的 `opus_preserves_tone_and_metadata_across_packets_and_a_loss` 让本地解码器和独立创建的 libopus 解码器消费相同的有声包序列。两边都丢弃第 4 包，逐样本核对补偿帧和恢复后的输出，且确认参考补偿帧有声。PCMU 单独核对静音码、端值和正负样本。[本地 GoogleTest](../tests/audio_codec/audio_codec_test.cpp) · [vsaiortc G.711 测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_g711.py)
