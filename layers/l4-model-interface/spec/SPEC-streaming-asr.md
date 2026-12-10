# 流式语音识别

调用方提供有序音频、一个识别提供商和一个取消信号。可以直接传入 16 kHz PCM，也可以从 C++ 原生引擎接入 48 kHz PCM。返回的异步迭代器适合在识别期间更新字幕，并在每个片段定稿时保存文本。

## 公共契约

| 接口 | 调用方可观察到的行为 |
|---|---|
| `frameSpeechAudio(addonPath, source, signal)` | Node 绑定按需读取 48 kHz 单声道 PCM16，接受不同长度的 `Int16Array` 和子视图。每个输出都有独立的样本存储。每帧 320 个样本，正常结束时返回剩余的实际样本。该函数在迭代时加载指定的原生模块。 |
| `PcmChunk` | 单声道 S16，`sampleRateHz` 固定为 16000。`startSample` 是输出流内从零开始的样本偏移，下一块紧接上一块。时刻（秒）为 `startSample / sampleRateHz`。 |
| `provider.transcribe(audio, signal)` | 返回独立的异步事件流。首次迭代时打开连接，按序消费音频并产生文本。可用 `AbortSignal.timeout(ms)` 设置调用方的时间预算。 |
| `partial` / `final` | `partial` 是当前片段的临时文本，可以被后续文本替换。`final` 提交一个片段，随后仍可收到下一段。正常迭代结束表示整路完成。Vosk 过滤空文本，静音可以产生零条事件。 |
| 失败、取消与背压 | 提供商通过拒绝迭代交付失败，稳定错误码为 `invalid_audio`、`connection_failed`、`protocol_error`。保留上游抛出的异常和调用方的取消原因。暂停取结果时不预读无限音频。可能阻塞的音源应在同一个信号上解除其挂起的读取。 |

以下示例位于仓库根目录的 TypeScript 应用中。`source` 产生 48 kHz 单声道 PCM16，`signal` 由应用持有；两个提供商调用之间各自创建流。

```ts
import { frameSpeechAudio } from "./bindings/node/speech_audio.ts";
import { VoskAsrProvider } from "./layers/l4-model-interface/src/vosk.ts";

const audio = frameSpeechAudio("./build-speech/bindings/node/meili_speech.node", source, signal);
const recognizer = new VoskAsrProvider("ws://127.0.0.1:2700");
for await (const event of recognizer.transcribe(audio, signal)) {
  if (event.type === "final") saveSegment(event.text);
  else updateLiveCaption(event.text);
}
```

## 麦克风采集

在 Linux 的 Node 应用中，`captureMicrophone(addonPath, options, signal)` 返回可以直接交给 `AsrProvider` 的迭代器。第一次 `next()` 打开设备。`device` 默认为 ALSA 的 `default`，`capacityFrames` 默认为 8，接受 1 至 1024 的整数。

```ts
import { captureMicrophone } from "./bindings/node/microphone_capture.ts";

const signal = AbortSignal.timeout(30_000);
const microphone = captureMicrophone("./build-mic/bindings/node/meili_speech.node", {}, signal);
try {
  for await (const event of provider.transcribe(microphone, signal)) {
    if (event.type === "final") saveSegment(event.text);
  }
} finally {
  await microphone.return();
}
```

- **交付与所有权**。专用线程从 L2 读取有效的 48 kHz 单声道 PCM 前缀，经 L3 转成 16 kHz，每帧 320 个 S16 样本。Node-API 将通知投递至 JS 线程，在该线程把 PCM 复制到独立的 `Int16Array`。保留或修改已交付帧不影响后续帧。`startSample` 从零连续递增。
- **慢消费者**。容量覆盖正在跨线程投递和已经到达 JS、尚未交给读取者的帧。每次仅允许一个挂起的 `next()`，并发读取以 `invalid_state` 拒绝。队列达到容量后若又产出一帧，则停止设备、丢弃积压并以 `capacity_exceeded` 终止流。ASR 据此知道音频已经中断。
- **退出**。`break` 或 `return()` 停止采集并等待设备释放。等待中的读取随 `return()` 正常结束。取消信号使读取以原始 `signal.reason` 拒绝，设备错误以 `adapter_failed` 交付。终止时舍弃未交付的采集数据和重采样尾部。及时退出依赖 PCM 实现遵守 ALSA 非阻塞读取约定。例如 `file` 插件从空 FIFO 读取时，写端须解除插件内部的阻塞，设备才会关闭。
- **控制协议**。同一份 proto3 schema 定义 `open` 和 `close`。TS 端使用 Google 的生成代码和 `google-protobuf` 编码请求，C++ 使用 `protoc` 在构建时生成的类型与 `libprotobuf-lite` 解码。每次打开返回一个专属句柄，关闭请求在该句柄上执行。PCM 通过 Node-API 单独交付。变更 schema 后在 `bindings/node` 运行 `npm ci && npm run generate`，提交更新后的 JS 生成文件。[协议](../../../bindings/proto/capture_control.proto) · [Google JS 生成代码](https://protobuf.dev/protobuf-javascript/) · [Google C++ 生成代码](https://protobuf.dev/reference/cpp/cpp-generated/)

进行中的 `next()` 持有设备直到收到帧、出错、`return()` 或取消。应用若放弃一次等待读取，应主动取消信号；需要限定最长等待时间时可用 `AbortSignal.timeout()`。

本地测试使用 ALSA 虚拟 PCM，比对实际采集的样本并检查释放。帧内容比对参考 TEN 的 Node 音频往返测试，帧的独立所有权参考 LiveKit 接收音频时的复制和句柄释放。[MeiLi 采集测试](../../../bindings/node/tests/microphone_capture.test.ts) · [TEN 帧内容断言](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/tests/ten_runtime/integration/nodejs/send_audio_frame_nodejs/send_audio_frame_nodejs_app/ten_packages/extension/default_extension_nodejs/src/index.ts#L84-L111) · [LiveKit 帧接收实现](https://github.com/livekit/node-sdks/blob/dea970519fccb101e6802f48bc5421ad3907c6da/packages/livekit-rtc/src/audio_frame.ts#L45-L56)

采集链的验频用例参考 LiveKit 在接收端分析已知正弦波的测试。虚拟 ALSA 设备输入 48 kHz 单声道 60 Hz 正弦波，测试从 `captureMicrophone` 连续收取 100 个 16 kHz 帧，核对样本偏移和每帧 320 个样本。测试按输出 PCM 的上升沿间距独立估频，允许整段偏差 1 Hz，并检查周期数和各周期间距，避免平均值掩盖局部音频缺口。[LiveKit 正弦波用例](https://github.com/livekit/node-sdks/blob/dea970519fccb101e6802f48bc5421ad3907c6da/packages/livekit-rtc/src/tests/e2e.test.ts#L279-L405) · [MeiLi 采集测试](../../../bindings/node/tests/microphone_capture.test.ts)

## Vosk 协议

每次调用创建一条 WebSocket。先发送采样率配置，然后按请求与应答顺序交换小端 PCM16 二进制消息和 JSON 识别结果。输入结束后发送上游要求的 EOF 文本，读取末段。提前断线、非法应答和正常的空末段分别处理。Vosk 的这一消息顺序以官方服务实现为依据。[Vosk 服务源码](https://github.com/alphacep/vosk-server/blob/47998a26f232252f7baaed53dd8ce89d38bbfbce/websocket/asr_server.py)

## 本地验收

| 用例 | 检查的边界 |
|---|---|
| `npm test` | Node 内建 WebSocket 客户端与独立的本地 ws 服务端交换真实网络消息。验证线上字节、分段结果、终止、取消及错误。 |
| CTest `l4.native_asr` | TypeScript 调用真实 Node-API 和 libsoxr。通过 `AsrProvider` 消费样本并验证流式产出、样本值、连续偏移和短尾。 |
| `npm run test:model` | 使用指定的本地 Vosk 模型服务、原生模块及真实语音，验证增量文字与最终文本中的已知词。 |

在 L4 目录执行 `npm ci`、`npm run typecheck` 和 `npm test`。原生模块的构建步骤见[项目 README](../../../README.md#本地流式语音识别)。

TEN 的 Azure ASR 测试在同一扩展上连续送入两轮音频，每轮结束时都要收到非空的定稿。MeiLi 复用同一个 Vosk 适配器，让两段极性相反的 PCM 经过原生分帧器。回环服务按实际收到的音频返回不同文本，测试分别核对每轮的定稿、整帧数和剩余的 41、7 个样本。这样可以发现第二轮误用上一轮样本偏移的问题。[MeiLi 原生 ASR 测试](../tests/native_asr.test.ts) · [TEN 两轮定稿用例](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/ten_packages/extension/azure_asr_python/tests/test_same_session_finalize_disconnect.py#L69-L87)

复现真实语音用例时，启动上文固定版本的 Vosk Python 服务，绑定 `127.0.0.1`，使用 vosk 0.3.45、websockets 10.4 和 `vosk-model-small-en-us-0.15`。将上游数字录音转换成 48 kHz、单声道、小端 S16 裸 PCM，例如运行 `ffmpeg -i test.wav -ac 1 -ar 48000 -f s16le speech48.raw`。把本地服务 URL、生成的 PCM 和原生模块的绝对路径分别放入 `MEILI_VOSK_URL`、`MEILI_REFERENCE_PCM48`、`MEILI_SPEECH_ADDON`，再执行 `npm run test:model`。[官方录音](https://github.com/alphacep/vosk-api/blob/3be6700ffe40f9af15c988f1dea247ad4d16ec76/python/example/test.wav) · [模型下载](https://alphacephei.com/vosk/models)

分块与排空用例参考 LiveKit 对切分后样本完整性的检查，识别流用例参考其关闭与发送错误测试。VideoSDK Agents 1.0.30 的 `videosdk/agents/stt/stt.py` 提供了增量与定稿的接口对照。Vosk 的字节协议和本项目的跨语言所有权由本地测试单独验证。[LiveKit 音频用例](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_audio_byte_stream.py) · [LiveKit 识别连接用例](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_stt_connection.py) · [VideoSDK Agents 源码包](https://pypi.org/project/videosdk-agents/1.0.30/)
