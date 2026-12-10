# 流式语音合成

一次调用接收一段完整文本，按需产出该文本的单声道 PCM16 音频。应用提供实现 `TtsProvider` 的合成器和一个取消信号。调用方可以读取原始采样率的音频，也可以交给 Node 绑定转换为 48 kHz 播放帧。[TypeScript 接口](../src/tts.ts) · [语音成帧规格](../../l3-media-engine/spec/SPEC-speech-framer.md)

## 调用

```ts
import { synthesizeSpeech, type TtsProvider } from "./layers/l4-model-interface/src/tts.ts";
import { framePlaybackAudio } from "./bindings/node/speech_audio.ts";

async function play(
  provider: TtsProvider,
  text: string,
  addonPath: string,
  signal: AbortSignal,
  writePcm: (samples: Int16Array) => Promise<void>,
) {
  const audio = synthesizeSpeech(provider, text, signal);
  for await (const frame of framePlaybackAudio(addonPath, audio, signal)) {
    await writePcm(frame.samples);
  }
}
```

等待一次写入完成后再拉取下一帧，可以把播放端的背压传回合成器。调用方可以用 `AbortController` 中止此条语音，也可以用 `AbortSignal.timeout` 约束等待时间。

## 提供商和调用方的约定

| 边界 | 可观察的行为 |
|---|---|
| 文本 | `synthesizeSpeech(provider, text, signal)` 惰性返回一个异步迭代器。首次读取时检查取消状态和文本，空串、纯空白或类型错误以 `TypeError` 拒绝。有效字符串原样交付提供商，保留标点和首尾空白。 |
| 输出格式 | 提供商通过 `synthesize(text, signal)` 产出 `SynthesizedAudioChunk`。每块有独立的、非共享的 `Int16Array` 有效存储，包含至少一个单声道有符号 16 位样本。整数采样率为 8,000 至 192,000 Hz，单次调用内固定。 |
| 样本时钟 | `startSample` 从零开始，是当前块在源采样率下的首个样本索引。下一块的偏移等于上一块偏移加样本数，两者均为安全整数。提供商交付满足契约的块，`synthesizeSpeech` 原样转发；播放绑定在进入 C++ 前校验格式和偏移。 |
| 正常读取 | 每次读只向提供商请求下一块，收到首块即可消费。正常迭代结束表示片段完成。最后一块按实际长度交付。 |
| 取消 | 提供商收到本次调用专用的信号。外部取消使进行中的读取立即以原始 `signal.reason` 拒绝，并请求关闭上游迭代器。即使消费者暂停在已收到的块上，取消也会请求释放资源。提供商应监听信号，停止实际推理或阻塞读写。 |
| 提前退出 | 读到一块后 `break` 会中止该次合成并等待提供商的 `return()` 清理。主动打断一个已经在等待的 `next()` 时使用外部信号。 |
| 失败 | 提供商的同步或异步故障以原错误交付。可能已经播放的前缀保留，调用方可据此决定后续动作。每次调用只发起一次合成。 |

## 本地验收

在 L4 目录运行 `node --test tests/tts.test.ts`。测试提供商按需交付已知 PCM，通过公共接口核对首次读取、精确样本、短尾、空白文本、部分交付后的故障、预先取消、读取悬挂时的取消、持有帧期间的取消，以及提前退出时的资源回收。同步读失败和清理同时失败时，断言调用方收到首个错误。[行为测试](../tests/tts.test.ts)

LiveKit 的 TTS 测试通过 PCM 格式和帧属性核对合成输出，也注入首帧前及发出部分音频后的提供商故障。VideoSDK Agents 1.0.30 的 `videosdk/agents/tts/tts.py` 用异步迭代器交付音频，并在消费者退出时取消未完成的合成任务。这里分别参考了这些测试和接口行为。验收样本由本机测试提供商生成，验证范围是接口、样本时钟与生命周期。[LiveKit TTS 测试](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_tts.py#L407-L453) · [VideoSDK Agents 源码包](https://pypi.org/project/videosdk-agents/1.0.30/)

原生播放有两项测试参考 TEN。TEN 的 Node 音频测试在接收端逐字节比对已知序列。MeiLi 对同采样率的 48 kHz PCM 做相同检查，将 1,973 个样本分两块输入，逐样本比对两帧和 53 个样本的尾帧。TEN 的 Fish Audio 测试在收到首块后取消，再验证新请求能送达音频并正常结束。MeiLi 在旧请求还有 37 个缓存样本时取消，等新请求开始后才放行旧音频，核对两路输出与结束状态。[MeiLi 原生播放测试](../tests/native_tts.test.ts) · [TEN 接收端样本比对](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/tests/ten_runtime/integration/nodejs/send_audio_frame_nodejs/send_audio_frame_nodejs_app/ten_packages/extension/default_extension_nodejs/src/index.ts#L87-L111) · [TEN 取消与重新合成](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/ten_packages/extension/fish_audio_tts_python/tests/test_client_cancel.py#L104-L130)

## Hugging Face 小模型回读

这项可选测试在 Linux CPU 上运行两个独立模型。Piper 将指定文本合成为 22,050 Hz PCM。音频经过项目的 TTS 播放接口转成 48 kHz，再由 ASR 成帧接口转成 16 kHz，送入本地 Vosk。测试比较归一化后的**整句**词序，并核对播放偏移、整帧长度和转换前后的总时长（误差最多一个播放样本）。[可执行测试](../tests/hf_speech.test.ts)

| 角色 | 固定模型文件 | 实际大小 |
|---|---|---|
| STT | [Vosk small en-US 0.15，HF 镜像](https://huggingface.co/ambind/vosk-model-small-en-us-0.15/tree/fce51643869da71f41241c10a524f7d5c0fed16e) | ZIP 41,205,931 字节，已与发布方的同版 ZIP 核对 SHA-256 |
| TTS | [Piper en_US-lessac-medium](https://huggingface.co/rhasspy/piper-voices/tree/7e394cbe8861b97c4b4bccbae60f2ce57dcd916f/en/en_US/lessac/medium) | ONNX 63,201,294 字节，随附配置 4,885 字节 |

先按项目 README 构建 `meili_speech_node`。下面从仓库根目录开始，把模型和 Python 依赖放入本地临时目录。

```sh
assets=$(mktemp -d)
export MEILI_SPEECH_ADDON="$PWD/build-speech/bindings/node/meili_speech.node"
export MEILI_PIPER_MODEL="$assets/en_US-lessac-medium.onnx"
export MEILI_PIPER_PYTHON="$assets/venv/bin/python"
export MEILI_VOSK_URL="ws://127.0.0.1:2700"

python3 -m venv "$assets/venv"
"$MEILI_PIPER_PYTHON" -m pip install 'piper-tts==1.4.1' 'onnxruntime==1.23.2' 'pathvalidate==3.3.1' 'vosk==0.3.45' 'websockets==10.4'

piper_voice=https://huggingface.co/rhasspy/piper-voices/resolve/7e394cbe8861b97c4b4bccbae60f2ce57dcd916f/en/en_US/lessac/medium
curl -fL "$piper_voice/en_US-lessac-medium.onnx" -o "$MEILI_PIPER_MODEL"
curl -fL "$piper_voice/en_US-lessac-medium.onnx.json" -o "$MEILI_PIPER_MODEL.json"
curl -fL 'https://huggingface.co/ambind/vosk-model-small-en-us-0.15/resolve/fce51643869da71f41241c10a524f7d5c0fed16e/vosk-model-small-en-us-0.15_c_.zip' -o "$assets/vosk.zip"
(cd "$assets" && sha256sum -c -) <<'SUMS'
5efe09e69902187827af646e1a6e9d269dee769f9877d17b16b1b46eeaaf019f  en_US-lessac-medium.onnx
efe19c417bed055f2d69908248c6ba650fa135bc868b0e6abb3da181dab690a0  en_US-lessac-medium.onnx.json
30f26242c4eb449f948e42cb302dd7a686cb29a3423a8367f99ff41780942498  vosk.zip
SUMS
unzip -q "$assets/vosk.zip" -d "$assets"
curl -fL 'https://raw.githubusercontent.com/alphacep/vosk-server/47998a26f232252f7baaed53dd8ce89d38bbfbce/websocket/asr_server.py' -o "$assets/asr_server.py"
VOSK_SERVER_INTERFACE=127.0.0.1 VOSK_SERVER_PORT=2700 "$MEILI_PIPER_PYTHON" "$assets/asr_server.py" "$assets/vosk-model-small-en-us-0.15" &
vosk_pid=$!
```

同一个终端看到服务日志 `server listening on 127.0.0.1:2700` 后运行下面两行。常规的 `npm test` 只运行本地协议与生命周期用例。

```sh
(cd layers/l4-model-interface && npm run test:hf)
kill "$vosk_pid"
```

回读方法参考 LiveKit 的合成音频独立转写测试。这里对两句固定短语要求逐词完全一致。输出样本时钟的检查参考 VideoSDK RTC 依赖 vsaiortc 的 Opus 测试。VideoSDK Agents 1.0.30 的公开源码包提供 TTS 流式输出与清理的接口对照。[LiveKit 回读断言](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_tts.py#L114-L146) · [vsaiortc 样本时钟用例](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_opus.py#L31-L48) · [VideoSDK Agents 发布包](https://pypi.org/project/videosdk-agents/1.0.30/)
