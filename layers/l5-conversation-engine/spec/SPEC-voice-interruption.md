# L5 麦克风 VAD 与自动打断

在模型发声期间持续读麦克风。检测到新发言时先停止本地播放，再用设备播放进度修剪 L4 会话历史。继续采集同一句话，在旧回复的历史修剪得到确认后，将保留的前缀与后续音频按顺序送入同一模型会话。

## 公共接口

`runAlsaVoiceConversation` 接受原生绑定路径、实现 `openConversation(signal)` 的 L4 提供商和 Linux ALSA 设备名。外部信号管理整次对话。默认捕获格式为 48 kHz 单声道，原生绑定向 L5 交付连续的 16 kHz PCM16；播放端处理每条模型回复的 24 kHz PCM16。应用也可以使用 `runVoiceConversation` 注入其他采集源或播放端。[设备入口](../src/alsa.ts) · [引擎与事件](../src/conversation.ts)

```ts
import { runAlsaVoiceConversation } from "@meili/conversation-engine";
import { createOpenAiRealtimeProvider } from "@meili/model-interface/openai-realtime";

const addonPath = process.env.MEILI_SPEECH_ADDON!;
const provider = createOpenAiRealtimeProvider({
  addonPath, apiKey: process.env.OPENAI_API_KEY!, model: "gpt-realtime-mini",
});
await runAlsaVoiceConversation({
  addonPath, provider, microphoneDevice: "default", speakerDevice: "default",
}, signal);
```

## 可观察行为

| 场景 | 行为 |
|---|---|
| 开口 | 每个麦克风流拥有独立的 WebRTC VAD 实例。默认模式 2，每 20 ms 分类一次，连续 5 个阳性帧确认开口。保留包括这 5 帧在内的最近 10 帧，避免丢失词首。分类短尾时补零，实际送模样本保持原长。[VAD](../src/vad.ts) · [libfvad](https://github.com/dpirch/libfvad) |
| 提交 | 连续 15 个 VAD 非语音帧结束发言。该段静音和语音一起提交；麦克风自然结束时也提交已开启的话轮。每次提交的样本偏移从零连续累加。 |
| 模型仍在生成或设备仍在播 | 立即阻止旧转写和音频的后续交付，请求播放端丢弃未播缓冲。ALSA 在 drop 前查询设备延迟，用已写设备帧数减去待播放帧数，再把 48 kHz 设备位置换算为本回复 24 kHz 的完整样本数。L4 用这个值执行 `reply.interrupt`。[设备计数](../../../bindings/node/reply_playback.ts) · [L4 打断契约](../../l4-model-interface/spec/SPEC-realtime.md#同一连接上的多轮语音和打断) |
| 尚未收到回复 ID | 麦克风照常收取。旧回复创建后按零个已播样本中断，旧音频不进入播放设备。 |
| 服务端确认较慢 | 麦克风和 VAD 持续运行，待提交 PCM 由 L5 持有。下一轮的写入在前一轮取消和历史修剪完成后开始。待写入量上限是 5 秒的语音样本，超过上限时整次调用报告错误，防止乱序或丢字。 |
| 收尾 | 正常麦克风 EOF 等待最后回复播放排空；外部取消或设备、模型失败会结束采集、播放和会话，释放 VAD，并向调用方交付最初的错误。 |

VAD 依据麦克风声道中的语音活动判断开口。使用扬声器外放的设备应提供回声已消除的近端采集信号，或使用耳机。声学回声消除、区分附和词的语义打断、更复杂的话轮结束模型属于单独的能力。

## 验收

在 L4 和本层目录分别运行 `npm ci`。本层使用 Node 24+。运行 `npm run typecheck && npm test` 验证真实 VAD、短时噪声、抢话时序、预滚、挂起确认、短尾与失败清理。定序回归可指定播放端只消费了 733 个样本，同时交给播放端的音频已经有 2,400 个样本，独立核对传给 L4 的截断参数。[VAD 用例](../tests/vad.test.ts) · [会话用例](../tests/conversation.test.ts)

在 Linux 上启用原生 ALSA、Node 采集、重采样与 Protobuf，将 `MEILI_SPEECH_ADDON` 设为构建出的 `meili_speech.node` 绝对路径。设备用例需要 `pulseaudio`、`pactl`、`pacat` 及 ALSA 的 Pulse 插件。测试脚本启动私有 PulseAudio 实例，分别建立虚拟麦克风与带时钟的播放设备。对播放器的独立监听检测到第一条回复已经发声后，才向麦克风送入第二句话。两路设备隔离，使用固定合成语音，可重复验证这条链路。[虚拟设备脚本](../tests/with_virtual_audio.sh)

- `npm run test:devices` 使用本地模型对端，验证真实采集、VAD、播放、截断和下一轮输入。[设备测试](../tests/virtual_voice.test.ts)
- `npm run test:openai` 使用环境中的 `OPENAI_API_KEY` 向 `gpt-realtime-mini` 发送同样的两句语音，检查服务端取消及历史修剪确认，并核对下一轮回复。[云端测试](../tests/openai_barge_in_model.test.ts)

## 源码对照

| 参考 | 在 MeiLi 中采用的设计或测试 |
|---|---|
| LiveKit 的播放测试在流尚未结束时打断，并从播放端取得进度；自适应打断用例检查重叠的用户发言能继续提交。[播放用例](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_playback.py#L561-L594) · [重叠话轮用例](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime_adaptive_interruption.py#L248-L263) | 播放量和已收量分别断言。中断旧回复时保留新人声，下一次提交逐样本检查。 |
| TEN 的 WebRTC VAD 用例区分前置静音、语音、尾静音，TTS 集成用例按标识等待打断确认。[VAD 测试](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/packages/example_extensions/webrtc_vad_cpp/tests/basic.cc#L120-L159) · [打断确认](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/integration_tests/tts_guarder/tests/test_append_interrupt.py#L566-L600) | 真语音、静音及低幅噪声分别测；通过延迟确认强制覆盖等待期间的麦克风采集。 |
| VideoSDK Agents 1.0.30 的 `speech_understanding.py` 将语音开始转成事件，`speech_generation.py` 区分 played 和 pushed；其 RTC 依赖 vsaiortc 的 `test_audio_stop_consumer` 检查停止消费者后的隔离。[Agents 源码包](https://pypi.org/project/videosdk-agents/1.0.30/#files) · [RTC 依赖测试源码包](https://pypi.org/project/vsaiortc/0.0.18/#files) | 把本地停播和模型历史修剪分成有序操作，并验证下一条回复使用新的播放端。 |
