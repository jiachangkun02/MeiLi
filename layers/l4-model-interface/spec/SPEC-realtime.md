# L4 Realtime 双向音频会话

应用通过 `streamRealtime(provider, audio, signal)` 向一个实时模型会话持续发送语音，同时迭代该会话返回的文本增量和音频块。每次调用创建独立连接。提供商适配器负责鉴权、协议解析、服务端错误和模型要求的音频格式；话轮判定与打断策略属于 L5。

## 调用契约

| 边界 | 可观察行为 |
|---|---|
| 建立 | 首次拉取事件时调用 `provider.open(signal)`。成功后取得独占的一对标准 Web Streams，再调用音频工厂。工厂和适配器使用同一个会话信号。握手失败时麦克风仍未打开。 |
| 输入 | `PcmChunk` 使用单声道 16 kHz PCM16。首块从样本 0 开始，块非空，偏移连续。错误格式抛出 `TypeError`。每次等待写入完成再取下一块；适配器在写入期间读取样本，若要长期持有可复用的输入缓冲，应自行复制。 |
| 输出 | 每个事件为文本增量 `{type: "text", text}` 或音频 `{type: "audio", chunk}`，按适配器的交付顺序读取。输出音频使用 `SynthesizedAudioChunk`，由适配器交付独立有效的样本和实际采样率。适配器负责对输出施加背压或限制自身缓冲。 |
| 半关闭 | 音频源自然结束时关闭输入写端。调用方继续迭代，可以读到模型的尾音频及最终文本，直到输出 EOF。 |
| 完成 | 模型输出关闭且积压事件已交付后，结束采集。消费者停在最后一个事件时也能释放设备，再次读取返回正常结束。 |
| 取消 | 外部信号可打断握手、输入或等待读取，并保留原始取消原因。应用在两次读取之间可以用 `break` 或 `return()` 退出；已有一次挂起的 `next()` 时使用外部信号。框架通知提供商中止、请求归还音频迭代器并释放本次读写端。适配器和音频源须响应该信号以中断底层操作。 |
| 失败 | 音频源失败、适配器写入失败或输出断开时，应用收到原始错误，已交付的前缀仍然有效。适配器将异常断线报告为流错误，将正常完成报告为关闭输出。 |

已有麦克风绑定可作为音频工厂传入，让会话结束同时停止采集。

```ts
const events = streamRealtime(provider, signal => captureMicrophone(addonPath, options, signal), controller.signal);
for await (const event of events) {
  if (event.type === "text") process.stdout.write(event.text);
  else await play(event.chunk);
}
```

## OpenAI Realtime 适配器

从包的 `/openai-realtime` 子路径创建提供商，传入服务端 API 密钥 `apiKey` 和已编译的 `meili_speech.node` 路径 `addonPath`。默认模型为 `gpt-realtime-mini`，可通过 `model` 和 `instructions` 指定模型与会话指令。[适配器源码](../src/openai_realtime.ts)

```ts
import { streamRealtime, type PcmChunk } from "@meili/model-interface";
import { createOpenAiRealtimeProvider } from "@meili/model-interface/openai-realtime";

const provider = createOpenAiRealtimeProvider({
  apiKey: process.env.OPENAI_API_KEY!,
  addonPath: process.env.MEILI_SPEECH_ADDON!,
});

function replyTo(utterance: AsyncIterable<PcmChunk>, signal: AbortSignal) {
  return streamRealtime(provider, () => utterance, signal);
}
```

**单轮入口 `streamRealtime` 每次调用使用独立连接。** 音频工厂在服务端确认 `session.updated` 后启动。适配器关闭服务端自动话轮检测，逐块将 16 kHz 输入经 L3/libsoxr 转为 24 kHz，使用 `input_audio_buffer.append` 上传小端 PCM16。音频源正常结束时，适配器先发送重采样尾部，再依次发送 `input_audio_buffer.commit` 和 `response.create`。应用应在一次发言结束时让音频源返回 EOF，需要取消整轮时使用中止信号。[L3 成帧契约](../../l3-media-engine/spec/SPEC-speech-framer.md)

模型回复的语音转写作为文本增量交付，音频增量使用独立的 24 kHz 单声道 PCM16 缓冲，首块从样本 0 开始。收到状态为 `completed` 的 `response.done` 时正常结束。如果服务端在此之前断开，即使 WebSocket 发出正常关闭码，也向调用方报告 `connection_failed`。适配器的 `protocol_error` 表示协议帧不合法，`provider_error` 表示服务端报告失败或未完成。[本地协议测试](../tests/openai_realtime.test.ts)

### 同一连接上的多轮语音和打断

调用 `provider.openConversation(signal)` 建立会话。每轮按序等待 `session.appendAudio(chunk)`，输入音频的 `startSample` 从零计数。应用决定发言何时结束，并调用 `session.commit()`。服务端建立回复后交付 `reply.id` 和单消费者事件流 `reply.events`。每条回复的音频从样本零开始，以 24 kHz 计数。读完一轮或确认打断后，可以在同一会话提交下一轮；相同的服务端会话保存对话历史。应用在 `finally` 中调用 `await session.close()`。

播放端开始打断时，应先停止本轮播放、清空自己的待播缓冲，并读取**本轮实际已消费**的 24 kHz 样本总数。随后调用 `await reply.interrupt(playedSamples)`。适配器停止向读者交付积压事件，取消仍在生成的回复，并将服务端会话历史修剪到已播位置。已播时长按毫秒向下取整；结果为零且服务端已创建语音条目时，等待删除该条目的确认。已完成生成、仍有待播音频的回复也可以在下轮开始前修剪。返回的 `status` 来自服务端的 `response.done`，`audioEndMs` 对应服务端确认的保留时长。迟到的旧音频或结束事件按回复 ID 归属。检测用户开口和报告声卡播放进度由调用方负责。[OpenAI 会话与打断协议](https://developers.openai.com/api/docs/guides/realtime-conversations)

| 上游依据 | 对应验收 |
|---|---|
| LiveKit 在一条会话连续请求回复，另用离线用例向新回复注入旧音频和旧结束事件，并区分未播放条目的删除和已播放条目的截断。[连续回复](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_realtime.py#L174-L186) · [迟到事件与截断](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_openai_realtime_model.py#L1472-L1551) | 本地对端统计连接次数，将旧事件插入新回复并核对交付结果，分别验证部分播放和零播放时的协议消息。 |
| TEN 的 TTS 集成测试在打断后匹配 `flush_id`，收到对应的 `tts_flush_end` 后继续处理后续组。[TEN 打断测试](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/integration_tests/tts_guarder/tests/test_append_interrupt.py#L566-L600) | 本地测试控制服务端结束和历史修剪确认的次序，验证打断承诺只在对应操作完成后兑现。 |
| VideoSDK Agents 1.0.30 的 `inference/realtime.py` 在 interrupt 时同时通知推理服务并停止本地音轨。其 RTC 依赖的 `test_audio_stop_consumer` 检查一个已停止的读者和仍可继续的读者。[Agents 源码包](https://pypi.org/project/videosdk-agents/1.0.30/#files) · [vsaiortc 测试源码包](https://pypi.org/project/vsaiortc/0.0.18/#files) | 验证旧回复读者结束而连接仍可用，下一轮接收独立的回复音频。 |

### 运行协议测试与云端测试

在 L4 目录设置 `MEILI_SPEECH_ADDON` 为原生绑定的绝对路径。运行 `npm run test:native`，测试会在本机监听临时 WebSocket 端口并使用测试凭据，验证握手、16→24 kHz 的实际音调和样本数、提交顺序、音频与转写输出，以及断线和取消。[原生绑定构建方法](../../../README.md#本地流式语音输出)

显式运行 `npm run test:openai-realtime` 才会使用 `OPENAI_API_KEY` 把固定语音上传到 OpenAI，产生一次真实的模型调用。输入是 Piper 的 `en_US-lessac-medium` 声线合成的英文 “Seven, four, two.”。合成时设置 `--noise-scale 0 --noise-w-scale 0`，22,050 Hz 原始音频经 MeiLi 播放和语音成帧器依次转为 48 kHz、16 kHz。随测试提供的夹具包含 21,734 个单声道 S16LE 样本，运行时直接读取。验收要求模型回复的转写归一化后为 `742`，同时返回样本偏移连续、至少 100 ms 且高于静音阈值的 24 kHz 音频。[固定语音](../tests/fixtures/seven-four-two.s16le) · [合成模型来源](SPEC-streaming-tts.md#hugging-face-小模型回读) · [云端验收代码](../tests/openai_realtime_model.test.ts)

## 本地验收和源码依据

多轮本地协议测试随 `npm run test:native` 或 CTest 的 `l4.openai_realtime_turns` 运行。显式执行 `npm run test:openai-realtime-turns` 会在一条云端连接中提交四次语音。前两轮分别复述数字、回忆中间一位；第三轮在有声 PCM 的前缀已按采样率消费后打断长计数；第四轮验证会话恢复。云测核对远端取消状态、确认的截断毫秒数、回复 ID 与可听返回音频。新增的两段 16 kHz 合成测试语音使用与单轮相同的 Piper 声线和成帧链。[本地多轮测试](../tests/openai_realtime_turns.test.ts) · [云端多轮测试](../tests/openai_realtime_turns_model.test.ts)

在 L4 目录运行 `npm run typecheck && npm test`。配置好 `MEILI_SPEECH_ADDON` 后运行 `npm run test:native`，或通过 CTest 运行 `l4.native_realtime`。纯 TypeScript 用例通过进程内提供商控制握手、写入与回复。跨层用例把 48 kHz 正弦波分段交给真实 Node-API/C++ 成帧器，在 Realtime 接收端检查首帧时机、16 kHz 样本时钟、频率、电平和短尾。[会话用例](../tests/realtime.test.ts) · [原生集成用例](../tests/native_realtime.test.ts)

| 上游参考 | 在 MeiLi 中验证的行为 |
|---|---|
| LiveKit 的模型与会话分别管理生命周期。Agents 测试送入 440 Hz 单声道音频，检查回复含有样本和正确采样率。RTC 的用例在接收端对已知音调验频。[会话接口](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/livekit-agents/livekit/agents/llm/realtime.py#L217-L352) · [模型测试](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_realtime.py#L188-L216) · [RTC 测试](https://github.com/livekit/node-sdks/blob/dea970519fccb101e6802f48bc5421ad3907c6da/packages/livekit-rtc/src/tests/e2e.test.ts#L279-L405) | 440 Hz 块在输入仍开放时原样返回；另用 60 Hz 输入跨过真实 48→16 kHz 成帧器，在消费端核对频率、总样本与尾块。 |
| TEN 的 Azure 实时连接分别提供发送和监听。Fish Audio 的 TTS 测试阻塞握手后取消，并检查可释放旧请求。[实时连接](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/ten_packages/extension/azure_mllm_python/realtime/connection.py#L84-L142) · [取消测试](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/ten_packages/extension/fish_audio_tts_python/tests/test_client_cancel.py#L88-L160) | 等待握手时取消，立即交付原始原因。迟到的读写端均被释放，音频源没有启动。 |
| VideoSDK Agents 1.0.30 的 `inference/realtime.py` 将音频输入与后台回复监听分开。其 RTC 依赖 vsaiortc 0.0.18 的 `tests/test_contrib_media.py::MediaRelayTest.test_audio_stop_consumer` 验证一个消费者停止后另一个仍收到音频。[Agents 源码包](https://pypi.org/project/videosdk-agents/1.0.30/#files) · [vsaiortc 测试源码包](https://pypi.org/project/vsaiortc/0.0.18/#files) | 在同一个提供商上创建两个会话并停止其中一个，另一个继续收到带有实际采样率的音频并正常结束。 |
